// SPDX-License-Identifier: GPL-2.0
/*
 * opd_touch_spi - OPD2407 (MT6897) NT36532 firmware download over the
 *                 standard Linux SPI core
 *
 * This is the SPI-core variant of opd-touch-nvt.c.  That module had to
 * program the MTK SPI2 host registers itself because the DTB bound the
 * controller to mediatek,mt6985-spi (31-byte FIFO).  The controller now
 * binds as mediatek,mt6991-spi and /sys/bus/spi/devices/spi0.0 exists, so
 * every frame here is a plain spi_message with a single spi_transfer:
 *
 *   page : tx {0xff, addr >> 15, (addr >> 7) & 0xff}           (3 bytes)
 *   write: tx {(addr & 0x7f) | 0x80, data...}                  (1 + n bytes)
 *   read : tx {addr & 0x7f, 0x00, 0xff...}                     (n + 2 bytes)
 *          and the data is rx[2 .. n + 1]
 *
 * One CS assertion per frame (cs_change = 0), msg_delay_us between frames.
 * A download frame carries the vendor's full 1 + 1024 bytes.
 *
 * Only the power/reset stage is copied from opd-touch-nvt.c (PMIF VTP,
 * GPIO73 AVDD, GPIO60 RESET, GPIO12 pinmux, prep/power/reset parameters).
 * The SPI host programming, spi2_message(), nvt_page() and the 31-byte
 * chunking of the old module are NOT used here.
 *
 * Firmware writing follows vendor Write_Partition()/nvt_write_sram() in
 * .../NT36532_noflash/nvt_drivers_nt36532_noflash.c byte for byte:
 *   - each partition size is incremented by one (vendor quirk),
 *   - 1024-byte chunks, page select before every chunk,
 *   - ILM first, then DLM.
 *
 * Download + start, start_mode=4 (default): the vendor
 * nvt_download_firmware_hw_crc() sequence, byte for byte (R1/R2):
 *   0. C16: vendor nvt_eng_reset() 0x7FFF80 = 0x5A + mdelay(1), optionally
 *      wrapped in a GPIO60 low(1 ms)/high(10 ms) pulse (reset_toggle=1)
 *   1. 0x1FB43E = 0x69, mdelay(5)              (BL reset, tBRST2FR = 5 ms)
 *   2. CRC bank from the image header:
 *        ILM 0x1FB528 = dst, 0x1FB518 = len, 0x1FB500 = img[0x18..0x1b]
 *        DLM 0x1FB52C = dst, 0x1FB530 = len, 0x1FB504 = img[0x1c..0x1f]
 *   3. ILM + DLM data, size+1 bytes, 1024 B per frame, page select per frame
 *   3b. C17: the two 0x100-byte header partitions the vendor also writes
 *      (extra_hdr=1, default, inside the data phase):
 *        HDR0 0x114128 <- payload[0x000..0x0ff] (size 0xff -> 0x100 B)
 *        HDR1 0x114228 <- payload[0x100..0x1ff] (size 0xff -> 0x100 B)
 *   4. 0x125860 = 0 (clear_len data bytes, default 1 => {0x60,0x00},
 *      as the vendor does at 0x5584/0x5594), 0x125850 = 0xAE
 *   5. 0x1FB50D = 1, mdelay(5)  (no write of 0, no POR_CD: hw_crc != 0)
 *   6. poll 0x125860: poll_tries x poll_interval_ms (default 200 x 10 ms),
 *      6-byte read, (b[1] & 0xf0) == 0xa0; progress every 10 tries
 *   Up to 3 attempts, each redoing steps 1..6; a failure prints
 *   0x1FB533/0x1FB534/0x1FB536 and the last 0x125860 value.
 *
 * The old sequence (0x1FB160 = 0, 0x1FB150 = 0xAE, BOOT_RDY 1/0) is kept as
 * start_mode=0..3 controls.  The vendor never touches 0x1FB150/0x1FB160:
 * neither exists in the NT36532 map; the BL status is 0x125860 and the
 * host command 0x125850.
 *
 * Usage (device side):
 *   insmod opd-touch-spi.ko                         # power/reset only
 *   insmod opd-touch-spi.ko read_id=1               # ID read after reset
 *   insmod opd-touch-spi.ko do_download=1           # parse + print plan
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 # real download (mode 4)
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 start_mode=2 speed_hz=1000000
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 write_bit7=0 crc_len_plus1=1
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 poll_tries=400 poll_interval_ms=5
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 reset_toggle=1   # vendor sw path
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 eng_reset=0      # control run
 *   insmod opd-touch-spi.ko do_download=1 dry_run=0 extra_hdr=0      # no HDR0/HDR1
 *   dmesg | grep opd_tp_spi
 *   rmmod opd_touch_spi
 *
 * write_bit7=1 (default) keeps the data-phase address byte at addr|0x80;
 * write_bit7=0 sends addr & 0x7f, the vendor nvt_write_sram() form.
 * crc_len_plus1=1 (default; hardware-verified: the BL CRC passes) writes the
 * CRC bank LENGTH as size+1, the number of bytes actually sent; 0 writes the
 * bare partition size.
 * poll_tries/poll_interval_ms (default 200/10 ms = 2 s) bound the 0xA0 wait
 * after the start sequence; the old 10 x 10 ms was too short for this BL.
 * After the data phase and before the start sequence the module reads ILM
 * 0x000000/0x000400 and DLM 0x100000 back (32 B each) and logs MATCH or
 * MISMATCH with both hex lines, so a BL CRC failure can be attributed to the
 * SRAM contents rather than the golden CRC/length.
 *
 * C17 diagnostics (read only, always on):
 *   - before the data phase the six CRC-bank registers are read back and
 *     compared with the plan (raw hex + little-endian value);
 *   - after 0x1FB50D=1 + 5 ms and before the first 0x125860 poll the HW CRC
 *     results 0x1FB520 (R_ILM) / 0x1FB524 (R_DLM) are read and compared with
 *     this image's golden 0x1518366D / 0x7E67F3CB and with the header CRCs,
 *     so a later 0x1FB533 = 0x07 can be judged as pass or fail.
 *
 * do_download=0 never touches the firmware file.  dry_run=1 (default) only
 * parses, validates and prints the download plan.  read_id=1 never blocks
 * do_download; it only adds two reads (0x1FB104, 0x1FB151) after the
 * power/reset stage.
 *
 * C14: after power/reset (and before any download) the probe always reads
 * ENB_CASC_REG 0x1FB12C bit0, the register the vendor uses to choose
 * mmap vs mmap_casc: 1 = Single Chip, 0 = Cascade Chip.
 *
 * auto_copy=1 adds the vendor's cascade handshake around the data phase
 * (nt36xxx_fw_update.c: "if (cascade_2nd_header_info)"):
 *   - before the first data chunk: TX_AUTO_COPY_EN 0x1FC925 = 0x56
 *     (nvt_tx_auto_copy_mode(); NT36532 auto_copy = CHECK_TX_AUTO_COPY_EN)
 *   - after ILM+DLM are written: poll 0x1FC925 (2-byte read, b[1]) until
 *     0x00, 200 x 1 ms (nvt_check_tx_auto_copy()), and log the elapsed time
 *     and the final byte.  A timeout is reported but does not abort the
 *     attempt: the CRC bank + 0x125860 evidence stays comparable.
 * auto_copy=0 (default) skips both steps.  The vendor gates this branch on
 * cascade_2nd_header_info (0x5540), not on the chip's cascade bit: it is
 * false for a single-header image like ours, so the vendor never writes
 * 0x56 here.
 *
 * clear_len (default 2) is the full length of the 0x125860 clear frame:
 * 2 => {0x60, 0x00}, i.e. nvt_write(0x60, zeros, clear_len - 1) data bytes.
 * The vendor's binary writes exactly 2 bytes (0x5584/0x5594); the old
 * 7-byte form also zeroed 0x125861..0x125865.
 *
 * eng_reset (default 1) writes 0x7FFF80 = 0x5A (page {0xff,0xff,0xff},
 * frame {0x80,0x5a}) plus mdelay(1) before the 0x69 of every download
 * attempt (nt36xxx.c nvt_eng_reset).  reset_toggle (default 0) adds the
 * vendor software path's pulse around it: GPIO60 low, 1 ms, eng reset,
 * GPIO60 high, 10 ms (nt36xxx_fw_update.c:774-780).  Neither runs on the
 * read_id path.
 *
 * On a failed attempt the diagnosis now also reads 0x1FB151 (BL status) and
 * the 6-byte 0x1FB104 ID next to the 0x1FB533 flags.
 *
 * ------------------------------------------------------------------------
 * P0 (2026-11-22): touch input, no DT change, no reflash
 * ------------------------------------------------------------------------
 * Everything above is unchanged (same parameters, same download).  On top
 * of it this module adds the "finger works" half:
 *
 *   - after a successful download it reads 0x1FB151; only when the high
 *     nibble is 0xA (fw running) it registers an input device and the IRQ,
 *     so a failed download never leaves an empty input device behind.
 *   - IRQ: GPIO9 comes from the existing DTB property novatek,irq-gpio
 *     through devm_gpiod_get_index(dev, "novatek,irq", 0, GPIOD_IN) and
 *     gpiod_to_irq() (legacy gpio_to_irq() is the same call under
 *     CONFIG_GPIOLIB_LEGACY=y).  irq_gpio=N overrides it with a global GPIO
 *     number.  request_threaded_irq(IRQF_ONESHOT | IRQF_NO_AUTOEN): all SPI
 *     work happens in the thread, never in hard IRQ context.
 *   - report: 108 bytes at EVENT_BUF 0x125800 (vendor POINT_DATA_LEN with
 *     NVT_SUPER_RESOLUTION_N=10).  Vendor layout, after the 2-byte SPI read
 *     header is stripped (our nvt_read() already does that):
 *        rpt[6*i + 0]      id = b >> 3, status = b & 7 (1=down, 2=move)
 *        rpt[6*i + 1..2]   raw x, big endian
 *        rpt[6*i + 3..4]   raw y, big endian
 *        rpt[6*i + 5]      touch width
 *        rpt[98 + i]       pressure
 *        checksum: (~sum(rpt[0..63]) + 1) == rpt[64]
 *     (vendor buf[1..108], so vendor buf[99+i] == rpt[98+i].)
 *   - input: name "NVTCapacitive", INPUT_PROP_DIRECT, MT-B with 10 slots,
 *     BTN_TOUCH, ABS_MT_POSITION_X/Y, TOUCH_MAJOR, PRESSURE.
 *   - coordinates: raw range raw_max_x x raw_max_y (firmware 20000 x 28000)
 *     is swapped/inverted and scaled to max_x x max_y (panel 2800 x 2000).
 *     Defaults: swap_xy=1 (the touch panel is portrait, the display is
 *     landscape), invert_x=0, invert_y=0 - verify with the four corners.
 *
 * Usage (device side):
 *   insmod opd-touch-p1.ko do_download=1 dry_run=0
 *   insmod opd-touch-p1.ko do_download=1 dry_run=0 swap_xy=0 invert_x=1
 *   insmod opd-touch-p1.ko do_download=1 dry_run=0 irq_type=1   # rising
 *   insmod opd-touch-p1.ko do_download=1 dry_run=0 input=0      # fw only
 *   dmesg | grep opd_tp_spi ; evtest
 *   rmmod opd_touch_p1
 *
 * ------------------------------------------------------------------------
 * P1 (2026-11-23): why does the BL not jump although ILM/DLM CRC "MATCH"?
 * ------------------------------------------------------------------------
 * Five new parameters, all default-off so the P0 behaviour is byte for byte
 * reproducible (crc_corrupt=0 post_probe_ms=0 post_probe_aa=0
 * post_boot_wait=0 casc=0):
 *
 *   crc_corrupt (E4)  deliberately break ONE golden CRC in the BL bank:
 *       1 = ILM golden ^ 0x00000001
 *       2 = DLM golden ^ 0x00000001
 *       3 = swap the ILM and DLM goldens
 *     With crc_diag=2 the 0x1FB533 flags are read right after BOOT_RDY, so
 *     "0x04 stays 0x04" vs "0x04 becomes 0x05/0x06/0x07" settles whether
 *     bit0/bit1 are ERROR bits (vendor nt36xxx_fw_update.c:1147-1170) and
 *     whether the BL really compares the golden at all.
 *
 *   post_probe_ms (E3)  > 0: after the start sequence sample
 *       0x1FB104 (6 B), 0x1FB533, 0x1FB50D, 0x125850, 0x125860
 *     once per ~1 ms for post_probe_ms iterations, and log every value
 *     change with its timestamp plus a per-register summary.  This tells a
 *     BL CRC-failure reset loop (transient valid ID) from "already jumped
 *     and hung" (constant 0xFE) from a lost slave (both 0xFE).
 *     No delay is added when it is 0 (the default path is unchanged).
 *
 *   post_probe_aa (E3)  after the sample loop write 0x1FB43E = 0xAA
 *     (vendor nvt_stop_crc_reboot() first move), wait 15 ms, read the ID
 *     again: a recovered ID means the chip was alive all along.
 *
 *   post_boot_wait (E5/Q5)  1 = vendor post-boot order: the first access
 *     after BOOT_RDY=1 + 5 ms is the 0x125860 RESET_STATE read; the
 *     crc_diag reads (0x1FB520/0x1FB524/0x1FB533) are then done only after
 *     the poll, never between BOOT_RDY and the first status read.
 *     0 (default) keeps the P0 order (crc_diag reads first).
 *
 *   casc (E5)  1 = force the vendor cascade branch even though the chip's
 *     0x1FB12C says Single: 0x1FC925 = 0x56 before the data phase and the
 *     200 x 1 ms poll for 0x1FC925 == 0 after it; a wait timeout fails the
 *     attempt exactly like the vendor.  The vendor gates that branch on the
 *     IMAGE header flag (payload[0x20] bit 1), which is 1 for
 *     FW_NT36532_HUAXING.img, so the vendor always runs it here.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/delay.h>
#include <linux/moduleparam.h>
#include <linux/fs.h>
#include <linux/vmalloc.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>

#define TAG "opd_tp_spi"

/* ------------------------------------------------------------------ */
/* parameters (all 0444: fixed at load time)                           */
/* ------------------------------------------------------------------ */
/* 0x125860 INIT poll defaults: the vendor 10 x 10 ms is too short for the
 * BL on this part, which needs ~1 s before it sets EVENT_RESET_COMPLETE.
 */
#define NVT_POLL_TRIES_DEFAULT		200
#define NVT_POLL_INTERVAL_MS_DEFAULT	10

static char *fw_path = "/lib/firmware/FW_NT36532_HUAXING.img";
module_param(fw_path, charp, 0444);
MODULE_PARM_DESC(fw_path, "FwUp container to download (do_download=1)");

static int do_download;
module_param(do_download, int, 0444);
MODULE_PARM_DESC(do_download, "1=parse the image, and write it unless dry_run=1");

static int dry_run = 1;
module_param(dry_run, int, 0444);
MODULE_PARM_DESC(dry_run, "1=only parse and print the download plan (default)");

static int msg_delay_us = 150;
module_param(msg_delay_us, int, 0444);
MODULE_PARM_DESC(msg_delay_us, "delay after each SPI frame, 0..20000 us (default 150)");

static int post_reset_ms = 100;
module_param(post_reset_ms, int, 0444);
MODULE_PARM_DESC(post_reset_ms, "wait after RESET release before the first frame, 0..1000 ms (default 100)");

static int prep = 1;
module_param(prep, int, 0444);
MODULE_PARM_DESC(prep, "1=GPIO73/GPIO60 to GPIO output driven low before powering");

static int power = 1;
module_param(power, int, 0444);
MODULE_PARM_DESC(power, "1=VTP on, AVDD on");

static int reset = 1;
module_param(reset, int, 0444);
MODULE_PARM_DESC(reset, "1=release RESET (GPIO60) and wait post_reset_ms (needs power=1)");

static int pinmux_prep = 1;
module_param(pinmux_prep, int, 0444);
MODULE_PARM_DESC(pinmux_prep, "1=set only GPIO12's nibble in 0x10005310 to SPI CSB func1 (no-op if already 1)");

static int start_mode = 4;
module_param(start_mode, int, 0444);
MODULE_PARM_DESC(start_mode, "post-download start: 0=legacy, 1=vendor sw-crc, 2=hw-crc image-header, 3=hw-crc computed, 4=vendor hw-crc verbatim (default)");

static int read_id;
module_param(read_id, int, 0444);
MODULE_PARM_DESC(read_id, "1=after power/reset and before any download, read 0x1FB104 (6 B) and 0x1FB151 (1 B)");

static unsigned int speed_hz;
module_param(speed_hz, uint, 0444);
MODULE_PARM_DESC(speed_hz, "0=DT default, else override spi->max_speed_hz (e.g. 1000000, 9600000)");

static int write_bit7 = 1;
module_param(write_bit7, int, 0444);
MODULE_PARM_DESC(write_bit7, "data-phase write address byte: 1=addr|0x80 (default), 0=addr&0x7f (vendor nvt_write_sram)");

static int crc_len_plus1 = 1;
module_param(crc_len_plus1, int, 0444);
MODULE_PARM_DESC(crc_len_plus1, "CRC bank LENGTH: 0=partition size, 1=size+1 (default, hardware-proven)");

static int crc_diag = 1;
module_param(crc_diag, int, 0444);
MODULE_PARM_DESC(crc_diag, "post-BOOT_RDY diagnostic reads: 0=none (clean control), 1=R_ILM/R_DLM (default), 2=1+0x1FB533/0x125850, 3=2+0x1FB533 right after 0x69 (sticky check)");

static int poll_tries = NVT_POLL_TRIES_DEFAULT;
module_param(poll_tries, int, 0444);
MODULE_PARM_DESC(poll_tries, "0x125860 INIT polls after the start sequence, 1..2000 (default 200)");

static int poll_interval_ms = NVT_POLL_INTERVAL_MS_DEFAULT;
module_param(poll_interval_ms, int, 0444);
MODULE_PARM_DESC(poll_interval_ms, "sleep between 0x125860 polls, 1..1000 ms (default 10)");

static int auto_copy;
module_param(auto_copy, int, 0444);
MODULE_PARM_DESC(auto_copy, "1=TX_AUTO_COPY_EN 0x1FC925=0x56 before data and poll it back to 0 after, 0=skip (default, vendor gated on cascade_2nd_header_info)");

static int clear_len = 2;
module_param(clear_len, int, 0444);
MODULE_PARM_DESC(clear_len, "0x125860 clear frame length 2..7 (default 2: {0x60,0x00}, vendor 0x5584/0x5594; 7 was the old form)");

static int extra_hdr = 1;
module_param(extra_hdr, int, 0444);
MODULE_PARM_DESC(extra_hdr, "1=also write the two 0x100 B header partitions HDR0 0x114128 / HDR1 0x114228 (default), 0=skip (control)");

static int eng_reset = 1;
module_param(eng_reset, int, 0444);
MODULE_PARM_DESC(eng_reset, "1=write 0x7FFF80=0x5A (vendor nvt_eng_reset) before every 0x69 (default 1)");

static int reset_toggle;
module_param(reset_toggle, int, 0444);
MODULE_PARM_DESC(reset_toggle, "1=GPIO60 low 1 ms -> eng reset -> GPIO60 high 10 ms before every 0x69 (vendor sw path, default 0)");

/* ---- P1: jump-failure experiments (E3/E4/E5), all default off ---- */
static int crc_corrupt;
module_param(crc_corrupt, int, 0444);
MODULE_PARM_DESC(crc_corrupt, "E4: 0=off (default), 1=ILM golden ^1, 2=DLM golden ^1, 3=swap ILM/DLM goldens");

static int post_probe_ms;
module_param(post_probe_ms, int, 0444);
MODULE_PARM_DESC(post_probe_ms, "E3: after the start sequence, sample 0x1FB104/0x1FB533/0x1FB50D/0x125850/0x125860 every ~1 ms this many times (0=off, no delay added)");

static int post_probe_aa;
module_param(post_probe_aa, int, 0444);
MODULE_PARM_DESC(post_probe_aa, "E3: after the post_probe_ms loop write 0x1FB43E=0xAA and read 0x1FB104 back (0=off)");

static int post_boot_wait;
module_param(post_boot_wait, int, 0444);
MODULE_PARM_DESC(post_boot_wait, "1=vendor post-boot order: first read after BOOT_RDY is 0x125860, no CRC diag reads before it; 0=P0 order (default)");

static int casc;
module_param(casc, int, 0444);
MODULE_PARM_DESC(casc, "E5: 1=force the vendor cascade branch (0x1FC925=0x56 before data, poll it to 0 after, timeout fails the attempt), 0=off (default)");

/* ---- P0: input + IRQ (only used once the firmware reports 0xA0..0xAF) ---- */
static int input_enable = 1;
module_param_named(input, input_enable, int, 0444);
MODULE_PARM_DESC(input, "1=register NVTCapacitive input device + GPIO9 IRQ after a successful download (default 1)");

static int input_force;
module_param(input_force, int, 0444);
MODULE_PARM_DESC(input_force, "1=register input/IRQ even when do_download=0 or 0x1FB151 is not 0xA0..0xAF (diagnostic, default 0)");

static int irq_gpio = -1;
module_param(irq_gpio, int, 0444);
MODULE_PARM_DESC(irq_gpio, "IRQ GPIO as a global GPIO number; -1 (default) reads novatek,irq-gpio from the DTB");

static int irq_type;
module_param(irq_type, int, 0444);
MODULE_PARM_DESC(irq_type, "IRQ trigger: 0=falling (default), 1=rising, 2=both edges, 3=low level, 4=high level");

static int irq_drain = 1;
module_param(irq_drain, int, 0444);
MODULE_PARM_DESC(irq_drain, "1=read and discard one report before enable_irq() (default 1)");

static int max_x = 2800;
module_param(max_x, int, 0444);
MODULE_PARM_DESC(max_x, "reported ABS_MT_POSITION_X maximum (panel pixels, default 2800)");

static int max_y = 2000;
module_param(max_y, int, 0444);
MODULE_PARM_DESC(max_y, "reported ABS_MT_POSITION_Y maximum (panel pixels, default 2000)");

static int raw_max_x = 20000;
module_param(raw_max_x, int, 0444);
MODULE_PARM_DESC(raw_max_x, "firmware raw x range before swap/scale (default 20000)");

static int raw_max_y = 28000;
module_param(raw_max_y, int, 0444);
MODULE_PARM_DESC(raw_max_y, "firmware raw y range before swap/scale (default 28000)");

static int swap_xy = 1;
module_param(swap_xy, int, 0444);
MODULE_PARM_DESC(swap_xy, "1=exchange raw x/y before scaling (default 1: portrait touch, landscape panel)");

static int invert_x;
module_param(invert_x, int, 0444);
MODULE_PARM_DESC(invert_x, "1=mirror the reported x axis (default 0)");

static int invert_y;
module_param(invert_y, int, 0444);
MODULE_PARM_DESC(invert_y, "1=mirror the reported y axis (default 0)");

static int check_csum = 1;
module_param(check_csum, int, 0444);
MODULE_PARM_DESC(check_csum, "1=drop reports whose 64-byte checksum fails (default 1), 0=parse anyway");

static int verbose;
module_param(verbose, int, 0444);
MODULE_PARM_DESC(verbose, "1=log the first touch reports (raw hex + points) and every checksum error (default 0)");

/* ------------------------------------------------------------------ */
/* register map (power/reset only; the SPI host is owned by the core)  */
/* ------------------------------------------------------------------ */
#define PA_PIO		0x10005000
#define PIO_SIZE	0x1000
#define PA_PMIF		0x1cc04000
#define PMIF_MAP_SIZE	0x900

#define PIO_DIR1	0x0010
#define PIO_DIR2	0x0020
#define PIO_DOUT0	0x0100
#define PIO_DOUT1	0x0110
#define PIO_DOUT2	0x0120
#define PIO_DIN0	0x0200

#define PIO_DOUT1_SET	0x0114		/* 0x10005114: GPIO60 bit28 release */
#define PIO_DOUT1_CLR	0x0118		/* 0x10005118: GPIO60 bit28 assert  */
#define PIO_DOUT2_SET	0x0124		/* 0x10005124: GPIO73 bit9  AVDD on */
#define PIO_DOUT2_CLR	0x0128		/* 0x10005128: GPIO73 bit9  AVDD off*/

#define PERI_GATE_SPI2	BIT(14)		/* only logged, never written here */

#define SWINF_ACC	0x880
#define SWINF_WDATA	0x884
#define SWINF_RDATA	0x894
#define SWINF_VLD_CLR	0x8a4
#define SWINF_STA	0x8a8

#define SWINF_IDLE	0x00
#define SWINF_WFVLDCLR	0x06
#define GET_SWINF(x)	(((x) >> 1) & 0x7)

#define PMIF_CMD_EXT_REG_READ	(0xC << 28)
#define PMIF_CMD_EXT_REG_WRITE	(0xE << 28)
#define PMIF_DELAY_US		2
#define PMIF_TIMEOUT_US		(10 * 1000)

#define MT6368_SID		5
#define MT6368_VTP_EN		0x1c87
#define MT6368_VTP_VOSEL_A	0x1da5
#define MT6368_VTP_VOSEL_B	0x1da4

/* ------------------------------------------------------------------ */
/* Novatek addresses / framing                                         */
/* ------------------------------------------------------------------ */
#define NVT_CMD_PAGE		0xff
#define NVT_BOOTLOADER_RESET	0x69	/* -> 0x1FB43E, chip stays in bootloader */
#define NVT_ENG_RST_ADDR	0x007fff80u	/* vendor ENG_RST_ADDR   */
#define NVT_ENG_RST_CMD		0x5a		/* vendor nvt_eng_reset() */

#define NVT_HW_REG_INFO		0x001fb104u
#define NVT_HW_REG_RST		0x001fb43eu
#define NVT_FW_STATUS		0x001fb151u
#define NVT_BL_HOST_CMD		0x001fb150u	/* legacy only: not in the map */
#define NVT_BL_RESET_STATE	0x001fb160u	/* legacy only: not in the map */
#define NVT_BL_BOOT_RDY		0x001fb50du
#define NVT_FW_RESET_STATE	0x00125860u	/* EVENT_BUF|RESET_COMPLETE (BL + runtime) */
#define NVT_FW_HOST_CMD		0x00125850u	/* EVENT_BUF|0x50, vendor writes 0xAE */

/* vendor cascade / TX auto-copy handshake (nt36xxx.c nvt_tx_auto_copy_mode,
 * nvt_check_tx_auto_copy; NT36532 hwinfo auto_copy = CHECK_TX_AUTO_COPY_EN)
 */
#define NVT_ENB_CASC_REG	0x001fb12cu	/* b0: 1=Single, 0=Cascade */
#define NVT_TX_AUTO_COPY_EN	0x001fc925u	/* <- 0x56, then poll b[1]==0 */
#define NVT_AUTO_COPY_CMD	0x56
#define NVT_AUTO_COPY_POLLS	200		/* vendor retry, 1 ms apart */
#define NVT_AUTO_COPY_POLL_US	1000

/* BL CRC result flags, read only on failure (vendor nvt_read_bld_hw_crc) */
#define NVT_BL_CRC_FLAGS	0x001fb533u	/* b0 ilm, b1 dlm, b2 crc done */
#define NVT_BL_DMA_CRC_FLAG	0x001fb534u
#define NVT_BL_DMA_CRC_EN	0x001fb536u

/* vendor Download_Firmware_HW_CRC timing / retry constants.  The vendor
 * RETRY_MAX for the INIT poll is 10 x 10 ms, but the BL on this part needs
 * clearly longer to bring the FW stack up, so poll_tries/poll_interval_ms
 * (default 200 x 10 ms = 2 s, see the parameter block) replace it.
 */
#define NVT_BL_RESET_WAIT_MS	5		/* fw:679, tBRST2FR        */
#define NVT_HWCRC_ATTEMPTS	3		/* retry > 2 gives up      */
#define NVT_POLL_REPORT_EVERY	10		/* progress line cadence   */

/* CRC bank, vendor nvt_set_bld_crc_bank(); the six registers share the
 * 0x1FB500 page, so one page select covers a whole partition bank.
 */
#define NVT_BL_ILM_DES		0x001fb528u	/* 3 B: ILM SRAM address  */
#define NVT_BL_ILM_LEN		0x001fb518u	/* 3 B: ILM size          */
#define NVT_BL_ILM_CK		0x001fb500u	/* 4 B: ILM golden CRC    */
#define NVT_BL_DLM_DES		0x001fb52cu	/* 3 B: DLM SRAM address  */
#define NVT_BL_DLM_LEN		0x001fb530u	/* 3 B: DLM size          */
#define NVT_BL_DLM_CK		0x001fb504u	/* 4 B: DLM golden CRC    */

/* C17: two 0x100-byte header partitions carried at the start of the NVT
 * payload; nvt_write_partition() sends len+1 bytes, so len = 0xff.
 */
#define NVT_HDR0_SRAM		0x00114128u
#define NVT_HDR1_SRAM		0x00114228u
#define NVT_HDR1_OFF		0x100u
#define NVT_HDR_LEN		0xffu		/* -> 0x100 bytes on the wire */

/* C17: HW CRC result registers (vendor R_ILM/R_DLM_CHECKSUM_ADDR, read only)
 * and the golden CRCs of this FW image (payload header 0x18/0x1c).
 */
#define NVT_R_ILM_CK		0x001fb520u	/* 4 B: computed ILM CRC */
#define NVT_R_DLM_CK		0x001fb524u	/* 4 B: computed DLM CRC */
#define NVT_GOLDEN_ILM_CRC	0x1518366du
#define NVT_GOLDEN_DLM_CRC	0x7e67f3cbu

#define NVT_ID_LEN		6
#define NVT_RAW_LEN		8

/* P0: touch report, vendor EVENT_BUF_ADDR (nt36xxx_mem_map.h:182) */
#define NVT_EVENT_BUF_ADDR	0x00125800u
#define NVT_POINT_DATA_LEN	108	/* vendor POINT_DATA_LEN, 10x super res */
#define NVT_POINT_CK_LEN	65	/* checksum covers rpt[0..63], ck in rpt[64] */
#define NVT_MT_MAX		10
#define NVT_IRQ_NAME		"opd-touch-p1"
#define NVT_VERBOSE_REPORTS	5	/* verbose=1: log the first N frames */

/* vendor NVT_TRANSFER_LEN in NT36532_noflash.h; full-size SPI-core frame */
#define NVT_DL_CHUNK		1024
#define NVT_FRAME_MAX		(NVT_DL_CHUNK + 1)

#define NVT_IMG_HDR_OFF		0x50		/* FwUp container: payload here */
#define NVT_IMG_PART_HDR	0x18		/* 6 x u32: ILM off/addr/len, DLM same */
#define NVT_IMG_BLOCK		0x1000
#define NVT_IMG_MAX		(8 << 20)

/* ------------------------------------------------------------------ */
/* state                                                               */
/* ------------------------------------------------------------------ */
struct pin_bits {
	const char *name;
	u32 mode_reg;
	u8 mode_shift;
	u32 dir_reg;
	u8 dir_bit;
	u32 dout_reg;
	u8 dout_bit;
	u32 dout_set;
	u32 dout_clr;
	bool saved;
	u32 s_mode;
	bool s_dir;
	bool s_dout;
};

struct opd_tp {
	struct spi_device *spi;
	struct mutex lock;

	void __iomem *pio;
	void __iomem *pmif;

	u8 *tx;
	u8 *rx;

	struct pin_bits pin_rst;
	struct pin_bits pin_avdd;

	bool vtp_on;
	bool avdd_on;
	bool rst_rel;
	u8 vtp_entry;

	u32 pio310_entry;
	bool pinmux_changed;

	/* P0: input + IRQ */
	struct input_dev *input;
	struct gpio_desc *irq_gpio_desc;
	int irq;
	bool input_registered;
	bool irq_requested;
	u32 irq_count;
	u32 csum_errors;
	u32 reports;
};

static DEFINE_SPINLOCK(pmif_lock);

static inline u32 r32(void __iomem *b, u32 o)
{
	return readl(b + o);
}

static inline void w32(void __iomem *b, u32 o, u32 v)
{
	writel(v, b + o);
}

static const char *opd_err_name(u32 e)
{
	switch (e) {
	case 1: return " (PMIF not ready)";
	case 2: return " (PMIF channel busy)";
	case 3: return " (PMIF command timeout)";
	case 4: return " (PMIF completion timeout)";
	case 5: return " (PMIC write argument)";
	case 6: return " (PMIC readback mismatch)";
	case 7: return " (AVDD DOUT readback)";
	case 8: return " (RESET DOUT readback)";
	case 9: return " (cleanup check)";
	case 10: return " (power precondition)";
	default: return "";
	}
}

/* ------------------------------------------------------------------ */
/* SPMI read/write (only 0x1C87 bit0 is ever written)                  */
/* ------------------------------------------------------------------ */
static int pmif_read8(struct opd_tp *tp, u8 sid, u16 addr, u8 *val)
{
	unsigned long flags;
	u32 sta, cmd, data;
	int ret;

	if (!tp->pmif)
		return 1;

	spin_lock_irqsave(&pmif_lock, flags);

	ret = readl_poll_timeout_atomic(tp->pmif + SWINF_STA, sta,
					GET_SWINF(sta) == SWINF_IDLE,
					PMIF_DELAY_US, PMIF_TIMEOUT_US);
	if (ret) {
		if (GET_SWINF(sta) == SWINF_WFVLDCLR)
			writel(1, tp->pmif + SWINF_VLD_CLR);
		spin_unlock_irqrestore(&pmif_lock, flags);
		return 1;
	}

	cmd = PMIF_CMD_EXT_REG_READ | ((u32)sid << 24) | addr;
	writel(cmd, tp->pmif + SWINF_ACC);

	ret = readl_poll_timeout_atomic(tp->pmif + SWINF_STA, sta,
					GET_SWINF(sta) == SWINF_WFVLDCLR,
					PMIF_DELAY_US, PMIF_TIMEOUT_US);
	if (ret) {
		spin_unlock_irqrestore(&pmif_lock, flags);
		return 3;
	}

	data = readl(tp->pmif + SWINF_RDATA);
	writel(1, tp->pmif + SWINF_VLD_CLR);
	spin_unlock_irqrestore(&pmif_lock, flags);

	*val = (u8)data;
	return 0;
}

static int pmif_write8(struct opd_tp *tp, u8 sid, u16 addr, u8 val)
{
	unsigned long flags;
	u32 sta;
	int ret;

	if (!tp->pmif)
		return 1;

	spin_lock_irqsave(&pmif_lock, flags);

	ret = readl_poll_timeout_atomic(tp->pmif + SWINF_STA, sta,
					GET_SWINF(sta) == SWINF_IDLE,
					PMIF_DELAY_US, PMIF_TIMEOUT_US);
	if (ret) {
		spin_unlock_irqrestore(&pmif_lock, flags);
		return 2;
	}

	writel(val, tp->pmif + SWINF_WDATA);
	writel(PMIF_CMD_EXT_REG_WRITE | ((u32)sid << 24) | addr,
	       tp->pmif + SWINF_ACC);

	ret = readl_poll_timeout_atomic(tp->pmif + SWINF_STA, sta,
					GET_SWINF(sta) == SWINF_IDLE,
					PMIF_DELAY_US, PMIF_TIMEOUT_US);
	spin_unlock_irqrestore(&pmif_lock, flags);
	return ret ? 2 : 0;
}

static int pmic_vtp_enable(struct opd_tp *tp, u8 enable)
{
	u8 before = 0, after = 0, want;
	int ret;

	if (enable > 1)
		return 5;

	ret = pmif_read8(tp, MT6368_SID, MT6368_VTP_EN, &before);
	if (ret)
		return ret;
	if ((before & 1) == enable)
		return 0;

	want = (before & ~1u) | enable;
	ret = pmif_write8(tp, MT6368_SID, MT6368_VTP_EN, want);
	if (ret)
		return ret;

	ret = pmif_read8(tp, MT6368_SID, MT6368_VTP_EN, &after);
	if (ret)
		return ret;
	return after == want ? 0 : 6;
}

/* ------------------------------------------------------------------ */
/* GPIO prep (GPIO73 AVDD, GPIO60 RESET), same bits as opd-touch-nvt.c */
/* ------------------------------------------------------------------ */
static u32 pb_mode(struct opd_tp *tp, const struct pin_bits *p)
{
	return (r32(tp->pio, p->mode_reg) >> p->mode_shift) & 0xf;
}

static bool pb_dir(struct opd_tp *tp, const struct pin_bits *p)
{
	return !!(r32(tp->pio, p->dir_reg) & BIT(p->dir_bit));
}

static bool pb_dout(struct opd_tp *tp, const struct pin_bits *p)
{
	return !!(r32(tp->pio, p->dout_reg) & BIT(p->dout_bit));
}

static void pb_set_mode(struct opd_tp *tp, const struct pin_bits *p, u32 mode)
{
	u32 v = r32(tp->pio, p->mode_reg);

	v = (v & ~(0xfu << p->mode_shift)) | ((mode & 0xf) << p->mode_shift);
	w32(tp->pio, p->mode_reg, v);
	wmb();
}

static void pb_set_dir(struct opd_tp *tp, const struct pin_bits *p, bool output)
{
	u32 v = r32(tp->pio, p->dir_reg);

	if (output)
		v |= BIT(p->dir_bit);
	else
		v &= ~BIT(p->dir_bit);
	w32(tp->pio, p->dir_reg, v);
	wmb();
}

static void pb_set_dout(struct opd_tp *tp, const struct pin_bits *p, bool value)
{
	w32(tp->pio, value ? p->dout_set : p->dout_clr, BIT(p->dout_bit));
	wmb();
}

static int opd_prep(struct opd_tp *tp)
{
	struct pin_bits *pins[2] = { &tp->pin_avdd, &tp->pin_rst };
	int i;

	pr_info(TAG ": prep: GPIO73/GPIO60 -> GPIO func0, output, driven low\n");

	for (i = 0; i < 2; i++) {
		struct pin_bits *p = pins[i];

		p->s_mode = pb_mode(tp, p);
		p->s_dir = pb_dir(tp, p);
		p->s_dout = pb_dout(tp, p);
		p->saved = true;

		pb_set_mode(tp, p, 0);
		if (pb_mode(tp, p) != 0) {
			pr_err(TAG ": prep %s: MODE readback %u, want 0\n",
			       p->name, pb_mode(tp, p));
			return -EIO;
		}
		pb_set_dout(tp, p, false);
		if (pb_dout(tp, p)) {
			pr_err(TAG ": prep %s: DOUT readback %u, want 0\n",
			       p->name, pb_dout(tp, p));
			return -EIO;
		}
		pb_set_dir(tp, p, true);
		if (!pb_dir(tp, p)) {
			pr_err(TAG ": prep %s: DIR readback %u, want 1 (output)\n",
			       p->name, pb_dir(tp, p));
			return -EIO;
		}
		pr_info(TAG ": prep %s: mode %u->0, dout %u->0, dir %s->out\n",
			p->name, p->s_mode, p->s_dout, p->s_dir ? "out" : "in");
	}
	return 0;
}

static void opd_unprep(struct opd_tp *tp)
{
	struct pin_bits *pins[2] = { &tp->pin_rst, &tp->pin_avdd };
	int i;

	for (i = 0; i < 2; i++) {
		struct pin_bits *p = pins[i];

		if (!p->saved)
			continue;

		pb_set_dout(tp, p, p->s_dout);
		pb_set_dir(tp, p, p->s_dir);
		pb_set_mode(tp, p, p->s_mode);
		p->saved = false;

		pr_info(TAG ": %s restored: mode=%u dir=%s dout=%u\n",
			p->name, pb_mode(tp, p), pb_dir(tp, p) ? "out" : "in",
			pb_dout(tp, p));
	}
}

/*
 * GPIO12 (CSB) nibble lives in bits [19:16] of 0x10005310.  The mt6991 SPI
 * driver only applies a pinctrl state when the DTB has one; doing the RMW
 * here mirrors the old module and is a no-op when the pad is already func1.
 */
static int opd_pinmux_prep(struct opd_tp *tp)
{
	u32 before = r32(tp->pio, 0x0310);
	u32 keep = before & ~0x000f0000u;
	u32 after;

	pr_info(TAG ": pinmux: 0x10005310=0x%08x gpio12 nibble=%u -> 1 (SPI CSB)\n",
		before, (before >> 16) & 0xf);

	if (((before >> 16) & 0xf) == 1) {
		pr_info(TAG ": pinmux: already func1, no write\n");
		return 0;
	}

	w32(tp->pio, 0x0310, keep | (1u << 16));
	wmb();
	tp->pio310_entry = before;
	tp->pinmux_changed = true;
	after = r32(tp->pio, 0x0310);

	if (((after >> 16) & 0xf) != 1) {
		pr_err(TAG ": pinmux: readback nibble=%u (want 1), reg=0x%08x\n",
		       (after >> 16) & 0xf, after);
		return -EIO;
	}
	if ((after & ~0x000f0000u) != keep) {
		pr_err(TAG ": pinmux: other nibbles changed: 0x%08x -> 0x%08x\n",
		       before, after);
		return -EIO;
	}
	pr_info(TAG ": pinmux ok: 0x10005310=0x%08x\n", after);
	return 0;
}

static void opd_pinmux_restore(struct opd_tp *tp)
{
	u32 v, want;

	if (!tp->pinmux_changed)
		return;

	v = r32(tp->pio, 0x0310);
	want = (v & ~0x000f0000u) | (((tp->pio310_entry >> 16) & 0xf) << 16);
	w32(tp->pio, 0x0310, want);
	wmb();
	tp->pinmux_changed = false;
	pr_info(TAG ": 0x10005310 gpio12 nibble restored to %u (reg=0x%08x)\n",
		(tp->pio310_entry >> 16) & 0xf, r32(tp->pio, 0x0310));
}

/* ------------------------------------------------------------------ */
/* power / reset stage (TouchPower.h order, same as opd-touch-nvt.c)   */
/* ------------------------------------------------------------------ */
static u32 opd_precondition(struct opd_tp *tp)
{
	u8 vtp = 0, vosel_b = 0, vosel_a = 0;
	int e;

	pr_info(TAG ": power: preconditions\n");

	if (!tp->pmif) {
		pr_err(TAG ": PMIF not mapped\n");
		return 1;
	}

	e = pmif_read8(tp, MT6368_SID, MT6368_VTP_EN, &vtp);
	if (e) {
		pr_err(TAG ": VTP enable read -> error %d%s\n", e,
		       opd_err_name(e));
		return e;
	}
	e = pmif_read8(tp, MT6368_SID, MT6368_VTP_VOSEL_B, &vosel_b);
	if (e) {
		pr_err(TAG ": VTP VOSEL(0x1da4) read -> error %d%s\n", e,
		       opd_err_name(e));
		return e;
	}
	e = pmif_read8(tp, MT6368_SID, MT6368_VTP_VOSEL_A, &vosel_a);
	if (e) {
		pr_err(TAG ": VTP VOSEL(0x1da5) read -> error %d%s\n", e,
		       opd_err_name(e));
		return e;
	}
	tp->vtp_entry = vtp;

	pr_info(TAG ":   VTP=0x%02x (bit0=%u), VOSEL 0x1da5 nibble=%u, 0x1da4 nibble=%u\n",
		vtp, vtp & 1, vosel_a & 0xf, vosel_b & 0xf);
	pr_info(TAG ":   gpio60 mode=%u gpio73 mode=%u dir60=%u dir73=%u dout60=%u dout73=%u\n",
		(r32(tp->pio, 0x0370) >> 16) & 0xf,
		(r32(tp->pio, 0x0390) >> 4) & 0xf,
		!!(r32(tp->pio, PIO_DIR1) & BIT(28)),
		!!(r32(tp->pio, PIO_DIR2) & BIT(9)),
		!!(r32(tp->pio, PIO_DOUT1) & BIT(28)),
		!!(r32(tp->pio, PIO_DOUT2) & BIT(9)));

	if ((vosel_a & 0xf) != 4 || (vosel_b & 0xf) != 0 ||
	    ((r32(tp->pio, 0x0370) >> 16) & 0xf) != 0 ||
	    ((r32(tp->pio, 0x0390) >> 4) & 0xf) != 0 ||
	    !(r32(tp->pio, PIO_DIR1) & BIT(28)) ||
	    !(r32(tp->pio, PIO_DIR2) & BIT(9)) ||
	    (r32(tp->pio, PIO_DOUT1) & BIT(28)) ||
	    (r32(tp->pio, PIO_DOUT2) & BIT(9))) {
		pr_err(TAG ": TOUCH POWER PRECONDITION FAILED\n");
		pr_err(TAG ":   need: VOSEL=4, aux=0, mode60=0, mode73=0, dir60=out, dir73=out, dout60=0, dout73=0\n");
		return 10;
	}
	pr_info(TAG ": preconditions OK\n");
	return 0;
}

static u32 opd_power_on(struct opd_tp *tp)
{
	u32 err;
	u8 vtp = tp->vtp_entry;

	usleep_range(2100, 2600);

	err = pmic_vtp_enable(tp, 1);
	pr_info(TAG ": iovdd_enable=%u%s\n", err, opd_err_name(err));
	if (err)
		return err;
	tp->vtp_on = !(vtp & 1);

	usleep_range(1000, 1500);
	w32(tp->pio, PIO_DOUT2_SET, BIT(9));	/* AVDD on */
	wmb();
	usleep_range(510, 800);
	if (!(r32(tp->pio, PIO_DOUT2) & BIT(9))) {
		pr_err(TAG ": power: AVDD DOUT readback -> error 7%s\n",
		       opd_err_name(7));
		return 7;
	}
	tp->avdd_on = true;
	pr_info(TAG ": AVDD on (gpio73 dout=1)\n");
	return 0;
}

static u32 opd_reset_release(struct opd_tp *tp)
{
	pr_info(TAG ": release RESET: gpio60 DOUT set (0x10005114 b28)\n");

	if (r32(tp->pio, PIO_DOUT1) & BIT(28))
		pr_warn(TAG ": gpio60 was already released before this step\n");

	w32(tp->pio, PIO_DOUT1_SET, BIT(28));
	wmb();
	if (post_reset_ms > 0)
		usleep_range(post_reset_ms * 1000, post_reset_ms * 1000 + 5000);
	if (!(r32(tp->pio, PIO_DOUT1) & BIT(28))) {
		pr_err(TAG ": reset release: DOUT readback -> error 8%s\n",
		       opd_err_name(8));
		return 8;
	}
	tp->rst_rel = true;
	pr_info(TAG ": reset released, waited %d ms (gpio60 dout=1)\n",
		post_reset_ms);
	return 0;
}

/* assert reset, AVDD off, VTP back; runs on remove and on probe failure */
static void opd_power_cleanup(void *data)
{
	struct opd_tp *tp = data;
	u32 cleanup = 0;

	if (tp->rst_rel || tp->avdd_on || tp->vtp_on) {
		pr_info(TAG ": cleanup: assert reset, AVDD off, VTP back to %u\n",
			tp->vtp_entry & 1);

		w32(tp->pio, PIO_DOUT1_CLR, BIT(28));
		wmb();
		usleep_range(2100, 2600);
		w32(tp->pio, PIO_DOUT2_CLR, BIT(9));
		wmb();
		usleep_range(1000, 1500);

		if (tp->vtp_on) {
			int e = pmic_vtp_enable(tp, tp->vtp_entry & 1);

			if (e)
				cleanup = (u32)e;
		}

		if ((r32(tp->pio, PIO_DOUT1) & BIT(28)) ||
		    (r32(tp->pio, PIO_DOUT2) & BIT(9)))
			cleanup = 9;

		if (cleanup)
			pr_err(TAG ": cleanup -> error %u%s\n", cleanup,
			       opd_err_name(cleanup));
		else
			pr_info(TAG ": cleanup ok (reset asserted, AVDD off, VTP=%u)\n",
				tp->vtp_entry & 1);

		tp->rst_rel = false;
		tp->avdd_on = false;
		tp->vtp_on = false;
	}

	opd_unprep(tp);
	opd_pinmux_restore(tp);
}

/* ------------------------------------------------------------------ */
/* Novatek frames through the SPI core                                 */
/* ------------------------------------------------------------------ */
/* One frame == one spi_message == one spi_transfer == one CS assertion. */
static int nvt_xfer(struct opd_tp *tp, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = tp->tx,
		.rx_buf = tp->rx,
		.len = len,
		.cs_change = 0,
	};
	struct spi_message msg;
	int ret;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);

	ret = spi_sync(tp->spi, &msg);
	if (msg_delay_us)
		udelay((unsigned int)msg_delay_us);
	return ret;
}

static int nvt_set_page(struct opd_tp *tp, u32 addr)
{
	tp->tx[0] = NVT_CMD_PAGE;
	tp->tx[1] = (addr >> 15) & 0xff;
	tp->tx[2] = (addr >> 7) & 0xff;
	return nvt_xfer(tp, 3);
}

/* CTP_SPI_WRITE(): address byte gets bit7 set */
static int nvt_write(struct opd_tp *tp, u32 addr, const u8 *data, size_t n)
{
	if (n + 1 > NVT_FRAME_MAX)
		return -EINVAL;

	tp->tx[0] = (u8)((addr & 0x7f) | 0x80);
	memcpy(tp->tx + 1, data, n);
	return nvt_xfer(tp, n + 1);
}

/*
 * Data-phase write only (nvt_write_partition): write_bit7 picks the address
 * byte form, so the CRC bank, 0x125850 and the BOOT_RDY writes never change.
 * write_bit7=0 is the vendor nvt_write_sram() form, addr & 0x7f.
 */
static int nvt_write_data(struct opd_tp *tp, u32 addr, const u8 *data, size_t n)
{
	if (n + 1 > NVT_FRAME_MAX)
		return -EINVAL;

	tp->tx[0] = (u8)((addr & 0x7f) | (write_bit7 ? 0x80 : 0x00));
	memcpy(tp->tx + 1, data, n);
	return nvt_xfer(tp, n + 1);
}

/* CTP_SPI_READ(): n + 2 bytes clocked, data in rx[2..n+1] */
static int nvt_read(struct opd_tp *tp, u32 addr, u8 *out, size_t n)
{
	size_t i, len = n + 2;
	int ret;

	if (len > NVT_FRAME_MAX)
		return -EINVAL;

	tp->tx[0] = (u8)(addr & 0x7f);
	tp->tx[1] = 0x00;
	for (i = 2; i < len; i++)
		tp->tx[i] = 0xff;
	memset(tp->rx, 0, len);

	ret = nvt_xfer(tp, len);
	if (ret)
		return ret;
	memcpy(out, tp->rx + 2, n);
	return 0;
}

static int nvt_write_addr(struct opd_tp *tp, u32 addr, u8 val)
{
	int ret = nvt_set_page(tp, addr);

	if (ret)
		return ret;
	return nvt_write(tp, addr, &val, 1);
}

/*
 * Early diagnostic reads (read_id=1): HW_REG_INFO 6-byte "id" and the
 * 0x1FB151 status byte, both straight after power/reset.  No 0x69 here.
 */
static void nvt_read_id_early(struct opd_tp *tp)
{
	u8 id[NVT_ID_LEN] = { 0 }, st = 0;
	int ret;

	ret = nvt_set_page(tp, NVT_HW_REG_INFO);
	if (!ret)
		ret = nvt_read(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);
	if (ret)
		pr_err(TAG ": read_id: 0x1fb104 read error %d\n", ret);
	else
		pr_info(TAG ": read_id: 0x1fb104 id=%*phN\n", NVT_ID_LEN, id);

	ret = nvt_set_page(tp, NVT_FW_STATUS);
	if (!ret)
		ret = nvt_read(tp, NVT_FW_STATUS, &st, 1);
	if (ret)
		pr_err(TAG ": read_id: 0x1fb151 read error %d\n", ret);
	else
		pr_info(TAG ": read_id: 0x1fb151=0x%02x\n", st);
}

/* vendor CheckSum(): sum(data[0..len]) + len, two's complement.  The extra
 * byte exists because the write phase sends len + 1 bytes per partition.
 */
static u32 nvt_part_checksum(const u8 *data, u32 len)
{
	u32 sum = 0, i;

	for (i = 0; i <= len; i++)
		sum += data[i];
	return ~(sum + len) + 1;
}

/* ------------------------------------------------------------------ */
/* firmware image (FwUp container, same parsing as opd-touch-nvt.c)    */
/* ------------------------------------------------------------------ */
struct nvt_fw_plan {
	u32 file_size;
	u32 img_off;
	u32 img_len;
	u32 write_size;
	u32 ilm_off, ilm_addr, ilm_len;
	u32 dlm_off, dlm_addr, dlm_len;
	u32 hdr_ilm_crc, hdr_dlm_crc;	/* img[0x18..0x1b], img[0x1c..0x1f] */
	u32 crc_got, crc_want;
	bool crc_ok;
};

static u32 nvt_rd32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
}

/* image tail: img[size-4] == (5 - sum(img[0..size-5]) - size) */
static void nvt_img_checksum(const u8 *img, u32 size, u32 *got, u32 *want)
{
	u32 sum = 0, i;

	for (i = 0; i + 4 < size; i++)
		sum += img[i];
	*got = nvt_rd32(img + size - 4);
	*want = 5 - sum - size;
}

/* last 4 KiB block whose last 3 bytes are "NVT"/"MOD" */
static u32 nvt_img_write_size(const u8 *img, u32 size)
{
	u32 off;

	for (off = size; off >= NVT_IMG_BLOCK; off -= NVT_IMG_BLOCK) {
		const u8 *t = img + off - 3;

		if (!memcmp(t, "NVT", 3) || !memcmp(t, "MOD", 3))
			return off;
	}
	return 0;
}

/* vendor nvt_set_bld_crc_bank(): DES/LEN 3 bytes, golden checksum 4 bytes */
static int nvt_crc_bank_part(struct opd_tp *tp, const char *name,
			     u32 des_addr, u32 len_addr, u32 ck_addr,
			     u32 sram, u32 size, u32 crc)
{
	u8 b[4];
	u32 len_val = size + (crc_len_plus1 ? 1 : 0);
	int ret;

	/* DES, LEN and CHECKSUM all live in the 0x1FB500 page */
	ret = nvt_set_page(tp, des_addr);
	if (ret)
		return ret;

	b[0] = sram & 0xff;
	b[1] = (sram >> 8) & 0xff;
	b[2] = (sram >> 16) & 0xff;
	ret = nvt_write(tp, des_addr, b, 3);
	if (ret)
		return ret;
	pr_info(TAG ": crc bank %s: 0x%06x <- 0x%06x (3 B)\n",
		name, des_addr, sram);

	b[0] = len_val & 0xff;
	b[1] = (len_val >> 8) & 0xff;
	b[2] = (len_val >> 16) & 0xff;
	ret = nvt_write(tp, len_addr, b, 3);
	if (ret)
		return ret;
	pr_info(TAG ": crc bank %s: 0x%06x <- 0x%06x (3 B) [crc_len_plus1=%d]\n",
		name, len_addr, len_val, crc_len_plus1);

	b[0] = crc & 0xff;
	b[1] = (crc >> 8) & 0xff;
	b[2] = (crc >> 16) & 0xff;
	b[3] = (crc >> 24) & 0xff;
	ret = nvt_write(tp, ck_addr, b, 4);
	if (ret)
		return ret;
	pr_info(TAG ": crc bank %s: 0x%06x <- 0x%08x (4 B)\n",
		name, ck_addr, crc);
	return 0;
}

/* read the six bank registers back so dmesg shows what the chip accepted */
static void nvt_crc_bank_readback(struct opd_tp *tp)
{
	static const struct {
		u32 addr;
		u8 len;
		const char *name;
	} rd[] = {
		{ NVT_BL_ILM_DES, 3, "ILM_DES" },
		{ NVT_BL_ILM_LEN, 3, "ILM_LEN" },
		{ NVT_BL_ILM_CK,  4, "ILM_CK " },
		{ NVT_BL_DLM_DES, 3, "DLM_DES" },
		{ NVT_BL_DLM_LEN, 3, "DLM_LEN" },
		{ NVT_BL_DLM_CK,  4, "DLM_CK " },
	};
	int i, ret = 0;

	for (i = 0; i < ARRAY_SIZE(rd); i++) {
		u8 v[4] = { 0 };
		u32 val = 0;
		u8 k;

		ret = nvt_set_page(tp, rd[i].addr);
		if (!ret)
			ret = nvt_read(tp, rd[i].addr, v, rd[i].len);
		if (ret) {
			pr_err(TAG ": crc bank readback %s: read error %d\n",
			       rd[i].name, ret);
			continue;
		}
		for (k = 0; k < rd[i].len; k++)
			val |= (u32)v[k] << (8 * k);	/* NVT reads low byte first */
		pr_info(TAG ": crc bank readback %s: 0x%06x=0x%0*x\n",
			rd[i].name, rd[i].addr, rd[i].len * 2, val);
	}
}

/*
 * C17: read the six CRC-bank registers back before the data phase, print the
 * raw bytes and compare them with the plan (NVT byte order is low byte first,
 * as in vendor nvt_read_bld_hw_crc()).
 */
static void nvt_crc_bank_diag(struct opd_tp *tp,
			      const struct nvt_fw_plan *pl)
{
	static const struct {
		u32 addr;
		u8 len;
		const char *name;
	} rd[] = {
		{ NVT_BL_ILM_DES, 3, "ILM_DES" },
		{ NVT_BL_ILM_LEN, 3, "ILM_LEN" },
		{ NVT_BL_ILM_CK,  4, "ILM_CK " },
		{ NVT_BL_DLM_DES, 3, "DLM_DES" },
		{ NVT_BL_DLM_LEN, 3, "DLM_LEN" },
		{ NVT_BL_DLM_CK,  4, "DLM_CK " },
	};
	u32 want[ARRAY_SIZE(rd)] = {
		pl->ilm_addr,
		pl->ilm_len + (crc_len_plus1 ? 1 : 0),
		pl->hdr_ilm_crc,
		pl->dlm_addr,
		pl->dlm_len + (crc_len_plus1 ? 1 : 0),
		pl->hdr_dlm_crc,
	};
	int i, ret;

	pr_info(TAG ": crc bank diag (before data phase)\n");

	for (i = 0; i < ARRAY_SIZE(rd); i++) {
		u8 v[4] = { 0 };
		u32 val = 0;
		u8 k;

		ret = nvt_set_page(tp, rd[i].addr);
		if (!ret)
			ret = nvt_read(tp, rd[i].addr, v, rd[i].len);
		if (ret) {
			pr_err(TAG ": crc bank %s: read error %d\n",
			       rd[i].name, ret);
			continue;
		}
		for (k = 0; k < rd[i].len; k++)
			val |= (u32)v[k] << (8 * k);

		pr_info(TAG ": crc bank %s raw %*phN\n", rd[i].name,
			rd[i].len, v);
		pr_info(TAG ": crc bank %s: 0x%06x=0x%08x want 0x%08x %s\n",
			rd[i].name, rd[i].addr, val, want[i],
			val == want[i] ? "MATCH" : "MISMATCH");
	}
}

/* start_mode 2/3: program both CRC banks before the data phase */
static int nvt_crc_bank_write(struct opd_tp *tp, const struct nvt_fw_plan *pl,
			      const u8 *ilm, const u8 *dlm, bool computed)
{
	u32 ilm_crc, dlm_crc;
	int ret;

	if (computed) {
		ilm_crc = nvt_part_checksum(ilm, pl->ilm_len);
		dlm_crc = nvt_part_checksum(dlm, pl->dlm_len);
	} else {
		ilm_crc = pl->hdr_ilm_crc;
		dlm_crc = pl->hdr_dlm_crc;
	}

	pr_info(TAG ": crc bank source: %s\n",
		computed ? "runtime CheckSum()" : "image header 0x18/0x1c");

	/* E4: deliberately break one golden so 0x1FB533 tells us whether the
	 * flags are error bits and whether the BL compares the golden at all.
	 */
	switch (crc_corrupt) {
	case 1:
		ilm_crc ^= 0x00000001u;
		break;
	case 2:
		dlm_crc ^= 0x00000001u;
		break;
	case 3: {
		u32 tmp = ilm_crc;

		ilm_crc = dlm_crc;
		dlm_crc = tmp;
		break;
	}
	default:
		break;
	}
	if (crc_corrupt)
		pr_warn(TAG ": E4 crc_corrupt=%d: ILM golden=0x%08x DLM golden=0x%08x (image says 0x%08x/0x%08x)\n",
			crc_corrupt, ilm_crc, dlm_crc, pl->hdr_ilm_crc,
			pl->hdr_dlm_crc);

	ret = nvt_crc_bank_part(tp, "ILM", NVT_BL_ILM_DES, NVT_BL_ILM_LEN,
				NVT_BL_ILM_CK, pl->ilm_addr, pl->ilm_len,
				ilm_crc);
	if (ret)
		return ret;
	ret = nvt_crc_bank_part(tp, "DLM", NVT_BL_DLM_DES, NVT_BL_DLM_LEN,
				NVT_BL_DLM_CK, pl->dlm_addr, pl->dlm_len,
				dlm_crc);
	if (ret)
		return ret;

	nvt_crc_bank_readback(tp);
	return 0;
}


/*
 * C12: read the partition back from SRAM after the data phase and compare it
 * with the image, so a BL CRC failure can be split into "data wrong" and
 * "golden/length wrong".  Typical NT36532 windows: ILM 0x000000 / 0x000400,
 * DLM 0x100000, 32 bytes each.
 */
#define NVT_RB_LEN	32

static bool nvt_readback_one(struct opd_tp *tp, const char *part, u32 sram,
			     const u8 *img, u32 avail, u32 off)
{
	u8 got[NVT_RB_LEN], want[NVT_RB_LEN];
	u32 addr = sram + off;
	bool same;
	int ret;

	if (off + NVT_RB_LEN > avail) {
		pr_warn(TAG ": readback %s +0x%03x: past partition (len 0x%x), skipped\n",
			part, off, avail);
		return true;
	}

	ret = nvt_set_page(tp, addr);
	if (!ret)
		ret = nvt_read(tp, addr, got, NVT_RB_LEN);
	if (ret) {
		pr_err(TAG ": readback %s @0x%06x: read error %d\n",
		       part, addr, ret);
		return false;
	}
	memcpy(want, img + off, NVT_RB_LEN);

	same = !memcmp(got, want, NVT_RB_LEN);
	pr_info(TAG ": readback %s @0x%06x (img+0x%03x) %s\n", part, addr, off,
		same ? "MATCH" : "MISMATCH");
	pr_info(TAG ":   sram %06x: %*phN\n", addr, NVT_RB_LEN, got);
	pr_info(TAG ":   img  +%04x: %*phN\n", off, NVT_RB_LEN, want);
	return same;
}

static void nvt_readback_verify(struct opd_tp *tp,
				const struct nvt_fw_plan *pl,
				const u8 *ilm, const u8 *dlm)
{
	int ok = 0, total = 0;

	pr_info(TAG ": readback: ILM 0x%06x +0x000/+0x400, DLM 0x%06x +0x000, %d B each\n",
		pl->ilm_addr, pl->dlm_addr, NVT_RB_LEN);

	total++; ok += nvt_readback_one(tp, "ILM", pl->ilm_addr, ilm,
					pl->ilm_len, 0x000);
	total++; ok += nvt_readback_one(tp, "ILM", pl->ilm_addr, ilm,
					pl->ilm_len, 0x400);
	total++; ok += nvt_readback_one(tp, "DLM", pl->dlm_addr, dlm,
					pl->dlm_len, 0x000);

	pr_info(TAG ": readback: %d/%d MATCH%s\n", ok, total,
		ok == total ? "" : " -> SRAM data differs, check write_bit7/data");
}

/*
 * Vendor nvt_write_sram()/Write_Partition(): size was already incremented
 * by the caller, every 1024-byte chunk re-selects the page, and the last
 * chunk carries the remainder (including the extra byte).
 */
static int nvt_write_partition(struct opd_tp *tp, u32 sram_addr,
			       const u8 *data, u32 len, const char *name)
{
	u32 total = len + 1;		/* vendor: size = size + 1 */
	u32 done = 0, addr = sram_addr, next_report = 0x8000;
	int ret;

	pr_info(TAG ": %s: sram=0x%06x len=%u write=%u chunks=%u\n",
		name, sram_addr, len, total,
		DIV_ROUND_UP(total, NVT_DL_CHUNK));

	while (done < total) {
		u32 chunk = min_t(u32, total - done, NVT_DL_CHUNK);

		/* vendor nvt_set_page(SRAM_addr) before every chunk */
		ret = nvt_set_page(tp, addr);
		if (ret)
			return ret;
		ret = nvt_write_data(tp, addr, data + done, chunk);
		if (ret)
			return ret;

		done += chunk;
		addr += NVT_DL_CHUNK;

		if (done >= next_report || done == total) {
			pr_info(TAG ": %s %u/%u\n", name, done, total);
			next_report = (done & ~0x3fffu) + 0x8000;
		}
	}
	return 0;
}

/*
 * C17: the vendor Write_Partition() loop also sends the two 0x100-byte header
 * partitions that sit at the start of the NVT payload (size 0xff, sent as
 * 0x100 bytes).  They are part of the data phase, so they go right after DLM
 * and before the readback / start sequence.
 */
static int nvt_write_extra_hdr(struct opd_tp *tp, const u8 *img, u32 img_len)
{
	int ret;

	if (!extra_hdr) {
		pr_info(TAG ": extra_hdr=0: HDR0/HDR1 skipped\n");
		return 0;
	}

	if (img_len < NVT_HDR1_OFF + NVT_HDR_LEN + 1) {
		pr_err(TAG ": extra_hdr: payload 0x%x too small for HDR1\n",
		       img_len);
		return -EINVAL;
	}

	ret = nvt_write_partition(tp, NVT_HDR0_SRAM, img, NVT_HDR_LEN, "HDR0");
	if (ret)
		return ret;
	return nvt_write_partition(tp, NVT_HDR1_SRAM, img + NVT_HDR1_OFF,
				   NVT_HDR_LEN, "HDR1");
}

static int nvt_start_sequence(struct opd_tp *tp)
{
	u8 zero = 0, ae = 0xae, one = 1;
	int ret;

	/* 1. clear the fw reset status (0x1FB160 = 0) */
	ret = nvt_write_addr(tp, NVT_BL_RESET_STATE, zero);
	if (ret)
		return ret;

	if (start_mode == 0) {
		/* legacy comparison path */
		pr_info(TAG ": start: legacy 0x1FB150=0xAE, 0x1FB43E=1\n");
		ret = nvt_write_addr(tp, NVT_BL_HOST_CMD, ae);
		if (ret)
			return ret;
		return nvt_write_addr(tp, NVT_HW_REG_RST, one);
	}

	/* 2. vendor nvt_fw_crc_enable(): HOST_CMD = 0xAE */
	if (start_mode >= 2)
		pr_info(TAG ": start: 0x1FB150=0xAE, BOOT_RDY 1/0 (hardware CRC path, mode %d)\n",
			start_mode);
	else
		pr_info(TAG ": start: 0x1FB150=0xAE, BOOT_RDY 1/0 (software CRC path)\n");
	ret = nvt_write_addr(tp, NVT_BL_HOST_CMD, ae);
	if (ret)
		return ret;

	/* 3. vendor nvt_boot_ready(): 1, mdelay(5), 0 */
	ret = nvt_write_addr(tp, NVT_BL_BOOT_RDY, 1);
	if (ret)
		return ret;
	mdelay(5);
	return nvt_write_addr(tp, NVT_BL_BOOT_RDY, 0);
}

/*
 * start_mode=4 helpers: the vendor nvt_download_firmware_hw_crc() sequence
 * (R1 §3, R2 §2B).  NT36532 has hw_crc = HWCRC_LEN_3Bytes, so the CRC bank
 * is mandatory and nvt_boot_ready() only writes BOOT_RDY = 1: no write of
 * 0 and no POR_CD (that branch is HWCRC_NOSUPPORT only, and POR_CD does not
 * exist on this part).
 */
static int nvt_read_reg(struct opd_tp *tp, u32 addr, u8 *out, size_t n)
{
	int ret = nvt_set_page(tp, addr);

	if (ret)
		return ret;
	return nvt_read(tp, addr, out, n);
}

/*
 * C14: vendor chip-select read (nt36xxx.c "check single or cascade"):
 * ENB_CASC_REG 0x1FB12C bit0 -> 1 = Single Chip, 0 = Cascade Chip.
 * The vendor reads it right after the ID match and picks mmap/mmap_casc.
 */
static void nvt_read_enb_casc(struct opd_tp *tp)
{
	u8 v = 0;
	int ret;

	ret = nvt_read_reg(tp, NVT_ENB_CASC_REG, &v, 1);
	if (ret) {
		pr_err(TAG ": enb_casc: 0x1fb12c read error %d\n", ret);
		return;
	}

	pr_info(TAG ": enb_casc=0x%02x (b0=%u) -> %s Chip\n", v, v & 1,
		(v & 1) ? "Single" : "Cascade");
	if (!(v & 1))
		pr_warn(TAG ": cascade detected: vendor would use mmap_casc + auto-copy\n");
}

/* auto_copy=1 or casc=1: vendor nvt_tx_auto_copy_mode(), CHECK_TX_AUTO_COPY_EN */
static int nvt_auto_copy_enable(struct opd_tp *tp)
{
	int ret;

	if (!auto_copy && !casc) {
		pr_info(TAG ": auto_copy=0 casc=0: 0x1fc925=0x56 skipped\n");
		return 0;
	}

	ret = nvt_write_addr(tp, NVT_TX_AUTO_COPY_EN, NVT_AUTO_COPY_CMD);
	if (ret) {
		pr_err(TAG ": auto_copy: 0x1fc925=0x56 write error %d\n", ret);
		return ret;
	}
	pr_info(TAG ": auto_copy: 0x1fc925 <- 0x%02x (before data phase)\n",
		NVT_AUTO_COPY_CMD);
	return 0;
}

/*
 * auto_copy=1 / casc=1: vendor nvt_check_tx_auto_copy(), 200 x 1 ms,
 * success when the byte AT 0x1FC925 is 0x00.
 *
 * Frame note: the vendor's CTP_SPI_READ(buf, 2) is address + ONE data byte,
 * and it checks buf[1].  Our nvt_read(addr, out, n) returns n *data* bytes,
 * so the equivalent is nvt_read(..., &b, 1) and b == 0.  P0 read two data
 * bytes and looked at the second one (0x1FC926), which is off by one and can
 * make every wait look like a timeout.
 */
static int nvt_auto_copy_wait(struct opd_tp *tp)
{
	u8 b = 0xff;
	ktime_t t0;
	s64 us;
	int i, ret;

	if (!auto_copy && !casc)
		return 0;

	t0 = ktime_get();
	for (i = 0; i < NVT_AUTO_COPY_POLLS; i++) {
		b = 0xff;
		ret = nvt_read_reg(tp, NVT_TX_AUTO_COPY_EN, &b, 1);
		if (ret) {
			pr_err(TAG ": auto_copy poll %d: 0x1fc925 read error %d\n",
			       i, ret);
			return ret;
		}
		if (b == 0x00)
			break;
		usleep_range(NVT_AUTO_COPY_POLL_US, NVT_AUTO_COPY_POLL_US);
	}
	us = ktime_to_us(ktime_sub(ktime_get(), t0));

	if (b != 0x00) {
		pr_err(TAG ": auto_copy: 0x1fc925 stuck at 0x%02x after %d x 1 ms (%lld us)\n",
		       b, NVT_AUTO_COPY_POLLS, us);
		return -ETIMEDOUT;
	}

	pr_info(TAG ": auto_copy: 0x1fc925=0x%02x after %d polls, %lld us\n",
		b, i + 1, us);
	return 0;
}

/*
 * C16: vendor nvt_eng_reset() (nt36xxx.c:627-633) plus the optional reset
 * pulse of the software download path (nt36xxx_fw_update.c:774-780):
 *   GPIO60=0 -> mdelay(1) -> 0x7FFF80=0x5A -> mdelay(1) -> GPIO60=1 -> mdelay(10)
 *
 * eng_reset=1 (default) writes 0x5A with the vendor frames: page select
 * {0xff, 0xff, 0xff} and write frame {0x00|0x80, 0x5a}.  reset_toggle=1
 * (default 0) adds the GPIO60 low/high pulse around it; with both set the
 * sequence is the vendor's verbatim.  Never called from the read_id path.
 */
static int nvt_eng_reset_dl(struct opd_tp *tp)
{
	int ret;

	if (reset_toggle) {
		pb_set_dout(tp, &tp->pin_rst, false);
		pr_info(TAG ": eng reset: gpio60=0 (RESET low, dout=%u), mdelay(1)\n",
			pb_dout(tp, &tp->pin_rst) ? 1 : 0);
		if (pb_dout(tp, &tp->pin_rst))
			pr_err(TAG ": eng reset: gpio60 DOUT readback 1 after assert\n");
		mdelay(1);
	}

	if (eng_reset) {
		pr_info(TAG ": eng reset: page {0xff,0xff,0xff} 0x7fff80=0x5a\n");
		ret = nvt_write_addr(tp, NVT_ENG_RST_ADDR, NVT_ENG_RST_CMD);
		if (ret) {
			pr_err(TAG ": eng reset: 0x7fff80=0x5a failed %d\n", ret);
			return ret;
		}
		pr_info(TAG ": eng reset: 0x7fff80=0x5a ok, mdelay(1)\n");
		mdelay(1);
	}

	if (reset_toggle) {
		pb_set_dout(tp, &tp->pin_rst, true);
		pr_info(TAG ": eng reset: gpio60=1 (RESET high, dout=%u), mdelay(10)\n",
			pb_dout(tp, &tp->pin_rst) ? 1 : 0);
		if (!pb_dout(tp, &tp->pin_rst))
			pr_err(TAG ": eng reset: gpio60 DOUT readback 0 after release\n");
		mdelay(10);
	}

	return 0;
}

/* vendor nvt_bootloader_reset_noflash(): 0x1FB43E = 0x69 + mdelay(5) */
static int nvt_bootloader_reset_dl(struct opd_tp *tp)
{
	int ret;

	pr_info(TAG ": vendor: 0x1FB43E=0x69, mdelay(%d)\n",
		NVT_BL_RESET_WAIT_MS);
	ret = nvt_write_addr(tp, NVT_HW_REG_RST, NVT_BOOTLOADER_RESET);
	if (ret)
		return ret;
	mdelay(NVT_BL_RESET_WAIT_MS);
	return 0;
}

/* read_id=1: ID reads after 0x69, i.e. with the chip inside the BL */
static void nvt_read_id_dl(struct opd_tp *tp)
{
	u8 id[NVT_ID_LEN] = { 0 }, st = 0;
	int ret;

	ret = nvt_read_reg(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);
	if (ret)
		pr_err(TAG ": post-0x69: 0x1fb104 read error %d\n", ret);
	else
		pr_info(TAG ": post-0x69: 0x1fb104 id=%*phN\n", NVT_ID_LEN, id);

	ret = nvt_read_reg(tp, NVT_FW_STATUS, &st, 1);
	if (ret)
		pr_err(TAG ": post-0x69: 0x1fb151 read error %d\n", ret);
	else
		pr_info(TAG ": post-0x69: 0x1fb151=0x%02x\n", st);
}

/*
 * vendor nvt_fw_crc_enable() + nvt_boot_ready() with hw_crc != 0:
 *   page 0x125800: one clear frame {0x60, 0x00, ...} zeroes clear_len - 1
 *   data bytes, then 0x125850 = 0xAE, BOOT_RDY = 1, mdelay(5).
 *   The vendor writes only 2 bytes (0x5584/0x5594); clear_len=2 is the
 *   default, 7 restores the old 0x125860..0x125865 form.
 */
static int nvt_start_hw_crc(struct opd_tp *tp)
{
	u8 zeros[6] = { 0 };
	size_t n = (size_t)clear_len - 1;
	u8 ae = 0xae;
	int ret;

	ret = nvt_set_page(tp, NVT_FW_RESET_STATE);
	if (ret)
		return ret;

	/* address byte 0x60 + n zero data bytes, one frame */
	ret = nvt_write(tp, NVT_FW_RESET_STATE, zeros, n);
	if (ret)
		return ret;
	pr_info(TAG ": clear 0x125860: %zu data byte(s) (%zu-byte frame, clear_len=%d)\n",
		n, n + 1, clear_len);

	/* same page, offset 0x50 */
	ret = nvt_write(tp, NVT_FW_HOST_CMD, &ae, 1);
	if (ret)
		return ret;
	pr_info(TAG ": start: 0x125850=0xAE (EVENT_MAP_HOST_CMD)\n");

	ret = nvt_write_addr(tp, NVT_BL_BOOT_RDY, 1);
	if (ret)
		return ret;
	pr_info(TAG ": start: 0x1FB50D=1, mdelay(5) (no BOOT_RDY=0, no POR_CD)\n");
	mdelay(5);
	return 0;
}

/*
 * C17: after 0x1FB50D=1 + 5 ms and before the first 0x125860 poll, read the
 * HW CRC results so a later 0x1FB533 = 0x07 (ilm/dlm flag + done) can be
 * judged.  Vendor order: G_ILM (image header) vs R_ILM (chip), same for DLM.
 */
static void nvt_crc_result_diag(struct opd_tp *tp,
				const struct nvt_fw_plan *pl)
{
	static const struct {
		u32 addr;
		u32 golden;
		const char *name;
	} rd[] = {
		{ NVT_R_ILM_CK, NVT_GOLDEN_ILM_CRC, "R_ILM" },
		{ NVT_R_DLM_CK, NVT_GOLDEN_DLM_CRC, "R_DLM" },
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(rd); i++) {
		u8 v[4] = { 0 };
		u32 val = 0;
		u32 hdr = i ? pl->hdr_dlm_crc : pl->hdr_ilm_crc;
		u8 k;

		ret = nvt_set_page(tp, rd[i].addr);
		if (!ret)
			ret = nvt_read(tp, rd[i].addr, v, 4);
		if (ret) {
			pr_err(TAG ": hw crc %s: read error %d\n",
			       rd[i].name, ret);
			continue;
		}
		for (k = 0; k < 4; k++)
			val |= (u32)v[k] << (8 * k);

		pr_info(TAG ": hw crc %s raw 0x%06x %*phN\n", rd[i].name,
			rd[i].addr, 4, v);
		pr_info(TAG ": hw crc %s=0x%08x golden(0x%08x) %s | image hdr(0x%08x) %s\n",
			rd[i].name, val, rd[i].golden,
			val == rd[i].golden ? "MATCH" : "MISMATCH",
			hdr, val == hdr ? "MATCH" : "MISMATCH");
	}
}

/*
 * Diagnostic only: read the BL CRC flags right after BOOT_RDY, before the
 * 0x125860 poll.  Once the BL leaves, the chip answers 0xFE on this board;
 * this records what the flags actually were at the moment the jump was
 * requested.  crc_diag=2 enables it.
 */
static void nvt_boot_ready_diag(struct opd_tp *tp)
{
	u8 v = 0;
	int ret;

	ret = nvt_set_page(tp, 0x001fb533);
	if (!ret)
		ret = nvt_read(tp, 0x001fb533, &v, 1);
	if (ret)
		pr_err(TAG ": post-rdy: 0x1fb533 read error %d\n", ret);
	else
		pr_info(TAG ": post-rdy: 0x1fb533 flags=0x%02x\n", v);

	ret = nvt_set_page(tp, NVT_FW_HOST_CMD);
	if (!ret)
		ret = nvt_read(tp, NVT_FW_HOST_CMD, &v, 1);
	if (ret)
		pr_err(TAG ": post-rdy: 0x125850 read error %d\n", ret);
	else
		pr_info(TAG ": post-rdy: 0x125850=0x%02x\n", v);

	ret = nvt_set_page(tp, NVT_BL_BOOT_RDY);
	if (!ret)
		ret = nvt_read(tp, NVT_BL_BOOT_RDY, &v, 1);
	if (ret)
		pr_err(TAG ": post-rdy: 0x1fb50d read error %d\n", ret);
	else
		pr_info(TAG ": post-rdy: 0x1fb50d=0x%02x\n", v);
}

/*
 * E3 (post_probe_ms > 0): 0xFE attribution sampler.
 *
 * After the start sequence the chip answers 0xFE everywhere within ~100 ms.
 * Three mechanisms still fit: (A) BL loops on a CRC failure (so a valid trim
 * ID appears transiently), (B) the BL really jumped and the FW immediately
 * hangs (0xFE constant, but 0xAA/0x69 still recovers the chip), (C) the SPI
 * slave/xdata window is lost.  Sampling the BL-visible ID + status once per
 * ~1 ms separates them.
 *
 * Grouped by page so one iteration is 3 page selects + 5 reads, and paced on
 * a 1 ms grid from t0.  Only value changes are logged (plus a summary), so
 * 200 samples add ~40 dmesg lines at most.
 */
#define NVT_PROBE_VALS		8
#define NVT_PROBE_LOG_MAX	48
#define NVT_PROBE_CANON_ID	"\x0e\x00\x04\x32\x65\x03"

struct nvt_probe_reg {
	u8 val[NVT_PROBE_VALS];
	u32 count[NVT_PROBE_VALS];
	s64 first_us[NVT_PROBE_VALS];
	s64 last_us[NVT_PROBE_VALS];
	u8 n;
};

struct nvt_probe_id {
	u8 val[NVT_PROBE_VALS][NVT_ID_LEN];
	u32 count[NVT_PROBE_VALS];
	s64 first_us[NVT_PROBE_VALS];
	s64 last_us[NVT_PROBE_VALS];
	u8 n;
};

static void nvt_probe_reg_add(struct nvt_probe_reg *s, u8 v, s64 t)
{
	int i;

	for (i = 0; i < s->n; i++) {
		if (s->val[i] == v) {
			s->count[i]++;
			s->last_us[i] = t;
			return;
		}
	}
	if (s->n < NVT_PROBE_VALS) {
		s->val[s->n] = v;
		s->count[s->n] = 1;
		s->first_us[s->n] = t;
		s->last_us[s->n] = t;
		s->n++;
	}
}

static void nvt_probe_id_add(struct nvt_probe_id *s, const u8 *id, s64 t)
{
	int i;

	for (i = 0; i < s->n; i++) {
		if (!memcmp(s->val[i], id, NVT_ID_LEN)) {
			s->count[i]++;
			s->last_us[i] = t;
			return;
		}
	}
	if (s->n < NVT_PROBE_VALS) {
		memcpy(s->val[s->n], id, NVT_ID_LEN);
		s->count[s->n] = 1;
		s->first_us[s->n] = t;
		s->last_us[s->n] = t;
		s->n++;
	}
}

static void nvt_post_probe(struct opd_tp *tp, int attempt)
{
	static const char * const nm[] = { "1fb533", "1fb50d", "125850",
					   "125860" };
	struct nvt_probe_reg reg[4];
	struct nvt_probe_id ids;
	u8 prev[4] = { 0xff, 0xff, 0xff, 0xff };
	u8 cur[4];
	u8 id[NVT_ID_LEN], prev_id[NVT_ID_LEN];
	ktime_t t0 = ktime_get(), t;
	s64 base, elapsed, now_us, next_us;
	u32 hits = 0, changes = 0, i, id_seen = 0;
	bool prev_valid = false;
	int r, ret;

	memset(reg, 0, sizeof(reg));
	memset(&ids, 0, sizeof(ids));
	memset(prev_id, 0, sizeof(prev_id));

	pr_info(TAG ": E3 probe (attempt %d): %d x ~1 ms sample of ID/0x1fb533/0x1fb50d/0x125850/0x125860 (post_probe_aa=%d)\n",
		attempt, post_probe_ms, post_probe_aa);

	for (i = 0; i < (u32)post_probe_ms; i++) {
		/* 1 ms grid; the SPI time of the sample itself is the only
		 * thing that can push an iteration later.
		 */
		next_us = (s64)(i + 1) * 1000;
		now_us = ktime_to_us(ktime_sub(ktime_get(), t0));
		if (next_us > now_us)
			usleep_range(next_us - now_us, next_us - now_us + 200);

		memset(id, 0xff, sizeof(id));
		memset(cur, 0xff, sizeof(cur));
		ret = nvt_set_page(tp, NVT_HW_REG_INFO);
		if (!ret)
			ret = nvt_read(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);

		if (!ret) {
			ret = nvt_set_page(tp, NVT_BL_CRC_FLAGS);
			if (!ret)
				ret = nvt_read(tp, NVT_BL_CRC_FLAGS, &cur[0], 1);
			if (!ret)
				ret = nvt_read(tp, NVT_BL_BOOT_RDY, &cur[1], 1);
			if (!ret)
				ret = nvt_read(tp, NVT_FW_HOST_CMD, &cur[2], 1);
			if (!ret)
				ret = nvt_read(tp, NVT_FW_RESET_STATE, &cur[3], 1);
		}
		if (ret) {
			pr_warn(TAG ": E3 probe %u: read error %d\n", i, ret);
			continue;
		}

		t = ktime_get();
		elapsed = ktime_to_us(ktime_sub(t, t0));

		nvt_probe_id_add(&ids, id, elapsed);
		for (r = 0; r < 4; r++)
			nvt_probe_reg_add(&reg[r], cur[r], elapsed);

		if (!memcmp(id, NVT_PROBE_CANON_ID, NVT_ID_LEN))
			hits++;
		id_seen++;

		if (!prev_valid || memcmp(id, prev_id, NVT_ID_LEN) ||
		    memcmp(cur, prev, sizeof(cur))) {
			changes++;
			if (changes <= NVT_PROBE_LOG_MAX)
				pr_info(TAG ": E3 probe t=%lldus id=%*phN 1fb533=%02x 1fb50d=%02x 125850=%02x 125860=%02x\n",
					elapsed, NVT_ID_LEN, id, cur[0],
					cur[1], cur[2], cur[3]);
			else if (changes == NVT_PROBE_LOG_MAX + 1)
				pr_info(TAG ": E3 probe: further changes not logged\n");
			memcpy(prev, cur, sizeof(prev));
			memcpy(prev_id, id, sizeof(prev_id));
			prev_valid = true;
		}
	}

	base = ktime_to_us(ktime_sub(ktime_get(), t0));
	pr_info(TAG ": E3 probe (attempt %d) summary: %u samples, %lld us total, %u value changes, canon_id hits=%u/%u\n",
		attempt, id_seen, base, changes, hits, id_seen);

	for (r = 0; r < 4; r++) {
		char line[160];
		size_t off = 0;
		int k;

		off += scnprintf(line + off, sizeof(line) - off, "%s:", nm[r]);
		for (k = 0; k < reg[r].n && off < sizeof(line); k++)
			off += scnprintf(line + off, sizeof(line) - off,
					 " 0x%02x x%u [%lld..%lldus]",
					 reg[r].val[k], reg[r].count[k],
					 reg[r].first_us[k], reg[r].last_us[k]);
		pr_info(TAG ": E3 probe %s\n", line);
	}
	for (r = 0; r < ids.n; r++)
		pr_info(TAG ": E3 probe id[%d]=%*phN x%u [%lld..%lldus]%s\n", r,
			NVT_ID_LEN, ids.val[r], ids.count[r],
			ids.first_us[r], ids.last_us[r],
			!memcmp(ids.val[r], NVT_PROBE_CANON_ID, NVT_ID_LEN) ?
				" (canonical BL id)" : "");

	if (!post_probe_aa)
		return;

	/* vendor nvt_stop_crc_reboot(): SW reset idle 0xAA, then look again */
	pr_info(TAG ": E3 probe: 0x1fb43e=0xAA (stop crc reboot), msleep(15)\n");
	ret = nvt_write_addr(tp, NVT_HW_REG_RST, 0xaa);
	if (ret) {
		pr_err(TAG ": E3 probe: 0x1fb43e=0xAA write error %d\n", ret);
		return;
	}
	msleep(15);
	memset(id, 0xff, sizeof(id));
	ret = nvt_read_reg(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);
	if (ret)
		pr_err(TAG ": E3 probe: post-0xAA 0x1fb104 read error %d\n", ret);
	else
		pr_info(TAG ": E3 probe: post-0xAA 0x1fb104=%*phN%s\n",
			NVT_ID_LEN, id,
			!memcmp(id, NVT_PROBE_CANON_ID, NVT_ID_LEN) ?
				" (chip is alive in BL)" : "");
	ret = nvt_read_reg(tp, NVT_BL_CRC_FLAGS, &cur[0], 1);
	pr_info(TAG ": E3 probe: post-0xAA 0x1fb533=0x%02x%s\n", cur[0],
		ret ? " (read error)" : "");
	ret = nvt_read_reg(tp, NVT_FW_RESET_STATE, &cur[3], 1);
	pr_info(TAG ": E3 probe: post-0xAA 0x125860=0x%02x%s\n", cur[3],
		ret ? " (read error)" : "");
}

/*
 * vendor nvt_check_fw_reset_state(RESET_STATE_INIT): sleep first, then a
 * 6-byte read at 0x125860; success when buf[1] (the first data byte) is
 * 0xA0..0xAF.  b[0] stays the address byte, as in the vendor buffer.
 *
 * The vendor loop stops after 10 x 10 ms; the BL needs longer, so the loop
 * runs poll_tries times with poll_interval_ms between reads.  Only every
 * NVT_POLL_REPORT_EVERY-th try is logged, plus the first, the hit and the
 * final value, so a 2 s wait does not flood dmesg.
 */
static int nvt_poll_hw_crc(struct opd_tp *tp)
{
	u8 last[6] = { 0 }, b[7];
	bool have_last = false;
	int i, ret, tries = poll_tries;

	if (tries < 1)
		tries = 1;
	if (tries > 2000)
		tries = 2000;

	pr_info(TAG ": poll 0x125860: up to %d x %d ms (%s)\n", tries,
		poll_interval_ms, "(first read after one interval)");

	ret = nvt_set_page(tp, NVT_FW_RESET_STATE);
	if (ret)
		return ret;

	for (i = 1; i <= tries; i++) {
		b[0] = NVT_FW_RESET_STATE & 0x7f;
		msleep(poll_interval_ms);
		ret = nvt_read(tp, NVT_FW_RESET_STATE, b + 1, 6);
		if (ret) {
			pr_err(TAG ": poll %d/%d: read error %d\n",
			       i, tries, ret);
			continue;
		}

		memcpy(last, b + 1, sizeof(last));
		have_last = true;

		if ((b[1] & 0xf0) == 0xa0) {
			pr_info(TAG ": poll %d/%d: 0x125860=%*phN -> success (b1=0x%02x)\n",
				i, tries, 6, b + 1, b[1]);
			return 0;
		}

		if (i == 1 || i == tries ||
		    (i % NVT_POLL_REPORT_EVERY) == 0)
			pr_info(TAG ": poll %d/%d: 0x125860=%*phN (b1=0x%02x, waiting)\n",
				i, tries, 6, b + 1, b[1]);
	}

	if (have_last)
		pr_err(TAG ": poll: no 0xA0..0xAF in %d x %d ms, last 0x125860=%*phN (b1=0x%02x)\n",
		       tries, poll_interval_ms, 6, last, last[1]);
	else
		pr_err(TAG ": poll: no 0xA0..0xAF in %d x %d ms, every read failed\n",
		       tries, poll_interval_ms);
	return -EIO;
}

/* failure diagnosis: vendor nvt_read_bld_hw_crc() flags + last status */
static void nvt_bld_crc_diag(struct opd_tp *tp)
{
	static const struct {
		u32 addr;
		const char *name;
	} rd[] = {
		{ NVT_BL_CRC_FLAGS, "0x1fb533 flags (b0 ilm, b1 dlm, b2 done)" },
		{ NVT_BL_DMA_CRC_FLAG, "0x1fb534 dma_crc_flag" },
		{ NVT_BL_DMA_CRC_EN, "0x1fb536 dma_crc_en" },
	};
	u8 b[6] = { 0 };
	u8 id[NVT_ID_LEN] = { 0 };
	u8 st = 0;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(rd); i++) {
		u8 v = 0;

		ret = nvt_read_reg(tp, rd[i].addr, &v, 1);
		if (ret)
			pr_err(TAG ": fail: %s read error %d\n", rd[i].name,
			       ret);
		else
			pr_info(TAG ": fail: %s = 0x%02x\n", rd[i].name, v);
	}

	/* C14: BL status and the 6-byte HW id, next to the CRC flags */
	ret = nvt_read_reg(tp, NVT_FW_STATUS, &st, 1);
	if (ret)
		pr_err(TAG ": fail: 0x1fb151 read error %d\n", ret);
	else
		pr_info(TAG ": fail: 0x1fb151 (BL status) = 0x%02x\n", st);

	ret = nvt_read_reg(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);
	if (ret)
		pr_err(TAG ": fail: 0x1fb104 read error %d\n", ret);
	else
		pr_info(TAG ": fail: 0x1fb104 id=%*phN\n", NVT_ID_LEN, id);

	ret = nvt_read_reg(tp, NVT_FW_RESET_STATE, b, sizeof(b));
	if (ret)
		pr_err(TAG ": fail: 0x125860 last read error %d\n", ret);
	else
		pr_info(TAG ": fail: 0x125860 last = %*phN\n", (int)sizeof(b), b);
}

static void nvt_report_last(struct opd_tp *tp)
{
	u8 ev = 0, bl = 0;
	int e_ev, e_bl;

	e_ev = nvt_set_page(tp, NVT_FW_RESET_STATE);
	if (!e_ev)
		e_ev = nvt_read(tp, NVT_FW_RESET_STATE, &ev, 1);
	e_bl = nvt_set_page(tp, NVT_BL_RESET_STATE);
	if (!e_bl)
		e_bl = nvt_read(tp, NVT_BL_RESET_STATE, &bl, 1);

	pr_err(TAG ": last: 0x125860=0x%02x%s 0x1fb160=0x%02x%s\n",
	       ev, e_ev ? " (read error)" : "",
	       bl, e_bl ? " (read error)" : "");
}

static int nvt_poll_start(struct opd_tp *tp)
{
	u8 last_ev = 0xff, last_bl = 0xff;
	bool ev_read = false, bl_read = false;
	int i;

	for (i = 0; i < 50; i++) {
		u8 ev = 0, bl = 0;
		int e_ev, e_bl;
		bool hit_ev, hit_bl;

		e_ev = nvt_set_page(tp, NVT_FW_RESET_STATE);
		if (!e_ev)
			e_ev = nvt_read(tp, NVT_FW_RESET_STATE, &ev, 1);
		e_bl = nvt_set_page(tp, NVT_BL_RESET_STATE);
		if (!e_bl)
			e_bl = nvt_read(tp, NVT_BL_RESET_STATE, &bl, 1);

		if (!e_ev) {
			last_ev = ev;
			ev_read = true;
		}
		if (!e_bl) {
			last_bl = bl;
			bl_read = true;
		}

		hit_ev = !e_ev && (ev & 0xf0) == 0xa0;
		hit_bl = !e_bl && (bl & 0xf0) == 0xa0;

		pr_info(TAG ": poll %d: 0x125860=%02x%s 0x1fb160=%02x%s%s\n",
			i, ev, hit_ev ? "*" : "", bl, hit_bl ? "*" : "",
			(e_ev || e_bl) ? " (read error)" : "");

		if (hit_ev || hit_bl) {
			pr_info(TAG ": poll hit: 0x%06x=0x%02x\n",
				hit_ev ? NVT_FW_RESET_STATE : NVT_BL_RESET_STATE,
				hit_ev ? ev : bl);
			return 0;
		}
		msleep(10);
	}

	pr_err(TAG ": no 0xA0..0xAF after 50 polls: 0x125860=0x%02x%s 0x1fb160=0x%02x%s\n",
	       last_ev, ev_read ? "" : " (read failed)",
	       last_bl, bl_read ? "" : " (read failed)");
	return -EIO;
}

static int nvt_verify(struct opd_tp *tp)
{
	u8 st = 0, id[NVT_ID_LEN], raw[NVT_RAW_LEN];
	int ret;

	ret = nvt_set_page(tp, NVT_FW_STATUS);
	if (!ret)
		ret = nvt_read(tp, NVT_FW_STATUS, &st, 1);
	if (ret)
		pr_err(TAG ": post-dl 0x1fb151 read error %d\n", ret);
	else
		pr_info(TAG ": post-dl 0x1fb151=0x%02x%s\n", st,
			(st & 0xf0) == 0xa0 ? " (fw running)" : "");

	memset(id, 0, sizeof(id));
	ret = nvt_set_page(tp, NVT_HW_REG_INFO);
	if (!ret)
		ret = nvt_read(tp, NVT_HW_REG_INFO, id, NVT_ID_LEN);
	if (ret)
		pr_err(TAG ": post-dl 0x1fb104 read error %d\n", ret);
	else
		pr_info(TAG ": post-dl 0x1fb104 id=%*phN\n", NVT_ID_LEN, id);

	memset(raw, 0, sizeof(raw));
	ret = nvt_set_page(tp, NVT_FW_RESET_STATE);
	if (!ret)
		ret = nvt_read(tp, NVT_FW_RESET_STATE, raw, NVT_RAW_LEN);
	if (ret)
		pr_err(TAG ": post-dl 0x125860 raw read error %d\n", ret);
	else
		pr_info(TAG ": post-dl 0x125860 raw=%*phN\n",
			NVT_RAW_LEN, raw);

	return 0;
}

/*
 * start_mode=4: the complete vendor nvt_download_firmware_hw_crc() body.
 * Every attempt redoes 0x69 + 5 ms, the CRC bank, the data phase and the
 * start sequence, so a CRC engine timeout is retried from a fresh BL state.
 */
static int nvt_download_vendor_hw_crc(struct opd_tp *tp,
				      const struct nvt_fw_plan *pl,
				      const u8 *img)
{
	const u8 *ilm = img + pl->ilm_off;
	const u8 *dlm = img + pl->dlm_off;
	int attempt, ret;

	for (attempt = 1; attempt <= NVT_HWCRC_ATTEMPTS; attempt++) {
		pr_info(TAG ": hw-crc attempt %d/%d\n", attempt,
			NVT_HWCRC_ATTEMPTS);

		/* C16: vendor eng reset (+ optional reset pulse), before 0x69 */
		ret = nvt_eng_reset_dl(tp);
		if (ret)
			goto fail;

		ret = nvt_bootloader_reset_dl(tp);
		if (ret)
			goto fail;

		if (read_id)
			nvt_read_id_dl(tp);

		/* E4 helper (crc_diag=3): is 0x1FB533 sticky?  Read it with a
		 * fresh BL, before the bank write and before the start.  A
		 * value other than 0x00 here means the "0x04 = pass" reading
		 * after BOOT_RDY is a latched leftover, not this attempt.
		 */
		if (crc_diag >= 3) {
			u8 flags = 0;

			if (!nvt_read_reg(tp, NVT_BL_CRC_FLAGS, &flags, 1))
				pr_info(TAG ": crc diag: 0x1fb533=0x%02x right after 0x69 (before bank/start; 0x00 = not sticky)\n",
					flags);
		}

		/* CRC bank, golden CRCs straight from the image header */
		ret = nvt_crc_bank_write(tp, pl, ilm, dlm, false);
		if (ret) {
			pr_err(TAG ": crc bank write failed %d\n", ret);
			goto fail;
		}

		/* C17: CRC-bank readback compared with the plan (read only) */
		nvt_crc_bank_diag(tp, pl);

		/* C14: vendor auto-copy mode, before the first data chunk */
		ret = nvt_auto_copy_enable(tp);
		if (ret)
			goto fail;

		ret = nvt_write_partition(tp, pl->ilm_addr, ilm, pl->ilm_len,
					  "ILM");
		if (!ret)
			ret = nvt_write_partition(tp, pl->dlm_addr, dlm,
						  pl->dlm_len, "DLM");
		if (ret) {
			pr_err(TAG ": data phase failed %d (chip stays in BL)\n",
			       ret);
			goto fail;
		}

		/* C17: the two 0x100 B header partitions, part of the vendor
		 * data phase, before the readback and the start sequence.
		 */
		ret = nvt_write_extra_hdr(tp, img, pl->img_len);
		if (ret) {
			pr_err(TAG ": header partition write failed %d\n", ret);
			goto fail;
		}

		/* C14: vendor nvt_wait_auto_copy() right after the data phase.
		 * A timeout is reported but the attempt continues, so the BL
		 * CRC and 0x125860 evidence stays comparable.
		 */
		ret = nvt_auto_copy_wait(tp);
		if (ret) {
			if (casc) {
				pr_err(TAG ": casc=1: 0x1fc925 never returned to 0; vendor aborts the attempt here\n");
				goto fail;
			}
			pr_warn(TAG ": auto_copy wait failed %d, continuing\n",
				ret);
		}

		/* C12: data phase done, chip still in BL: compare SRAM
		 * against the image before the CRC/start handshake.
		 */
		nvt_readback_verify(tp, pl, ilm, dlm);

		ret = nvt_start_hw_crc(tp);
		if (ret) {
			pr_err(TAG ": start sequence failed %d\n", ret);
			goto fail;
		}

		/* C17 diagnostic reads; crc_diag=0 is the clean control run.
		 * post_boot_wait=1 (Q5) keeps the vendor order: between
		 * BOOT_RDY+5 ms and the first 0x125860 read the vendor does
		 * nothing at all, so no CRC diag read may happen here.
		 */
		if (post_boot_wait) {
			pr_info(TAG ": post_boot_wait=1: vendor order, no read between BOOT_RDY and the first 0x125860 poll\n");
			if (post_probe_ms > 0)
				pr_warn(TAG ": post_boot_wait=1 + post_probe_ms=%d: the probe adds %d ms before that read\n",
					post_probe_ms, post_probe_ms);
		} else {
			if (crc_diag >= 1)
				nvt_crc_result_diag(tp, pl);
			if (crc_diag >= 2)
				nvt_boot_ready_diag(tp);
		}

		/* E3: opt-in 1 ms sampler, default off (no delay added) */
		if (post_probe_ms > 0)
			nvt_post_probe(tp, attempt);

		ret = nvt_poll_hw_crc(tp);
		if (!ret) {
			pr_info(TAG ": FW update Success (vendor hw-crc, attempt %d)\n",
				attempt);
			return 0;
		}

		if (post_boot_wait && crc_diag >= 1) {
			pr_info(TAG ": post_boot_wait=1: crc_diag reads after the failed poll (chip may already answer 0xFE)\n");
			nvt_crc_result_diag(tp, pl);
		}

		pr_err(TAG ": attempt %d: no 0xA0..0xAF in %d x %d ms polls\n",
		       attempt, poll_tries, poll_interval_ms);
fail:
		nvt_bld_crc_diag(tp);
		if (attempt < NVT_HWCRC_ATTEMPTS)
			pr_warn(TAG ": retrying the whole vendor sequence\n");
	}
	return -EIO;
}

static int nvt_fw_download(struct opd_tp *tp)
{
	struct nvt_fw_plan pl;
	struct file *f;
	loff_t sz, pos = 0;
	ssize_t got;
	u8 *buf;
	int ret;

	if (!fw_path || !*fw_path) {
		pr_err(TAG ": empty fw_path\n");
		return -EINVAL;
	}

	f = filp_open(fw_path, O_RDONLY, 0);
	if (IS_ERR(f)) {
		pr_err(TAG ": open %s -> %ld\n", fw_path, PTR_ERR(f));
		return -ENOENT;
	}
	sz = i_size_read(file_inode(f));
	if (sz <= NVT_IMG_HDR_OFF || sz > NVT_IMG_MAX) {
		pr_err(TAG ": bad file size %lld\n", sz);
		filp_close(f, NULL);
		return -EINVAL;
	}
	buf = vmalloc(sz);
	if (!buf) {
		pr_err(TAG ": vmalloc(%lld) failed\n", sz);
		filp_close(f, NULL);
		return -ENOMEM;
	}
	got = kernel_read(f, buf, sz, &pos);
	filp_close(f, NULL);
	if (got != sz) {
		pr_err(TAG ": read %zd of %lld\n", got, sz);
		ret = -EIO;
		goto out;
	}

	memset(&pl, 0, sizeof(pl));
	pl.file_size = (u32)sz;
	if (memcmp(buf, "FwUp", 4)) {
		pr_err(TAG ": no FwUp magic\n");
		ret = -EINVAL;
		goto out;
	}
	pl.img_off = NVT_IMG_HDR_OFF;
	pl.img_len = nvt_rd32(buf + 0x0c);
	if ((u64)pl.img_off + pl.img_len > pl.file_size ||
	    pl.img_len < NVT_IMG_PART_HDR) {
		pr_err(TAG ": payload %u invalid (file %u)\n",
		       pl.img_len, pl.file_size);
		ret = -EINVAL;
		goto out;
	}

	{
		const u8 *img = buf + pl.img_off;

		pl.ilm_off = nvt_rd32(img + 0x00);
		pl.ilm_addr = nvt_rd32(img + 0x04);
		pl.ilm_len = nvt_rd32(img + 0x08);
		pl.dlm_off = nvt_rd32(img + 0x0c);
		pl.dlm_addr = nvt_rd32(img + 0x10);
		pl.dlm_len = nvt_rd32(img + 0x14);
		pl.hdr_ilm_crc = nvt_rd32(img + NVT_IMG_PART_HDR);
		pl.hdr_dlm_crc = nvt_rd32(img + NVT_IMG_PART_HDR + 4);
		pl.write_size = nvt_img_write_size(img, pl.img_len);
		nvt_img_checksum(img, pl.img_len, &pl.crc_got, &pl.crc_want);
		pl.crc_ok = (pl.crc_got == pl.crc_want);
	}

	pr_info(TAG ": image %s: file=%u img_off=0x%x img_len=0x%x write_size=0x%x\n",
		fw_path, pl.file_size, pl.img_off, pl.img_len, pl.write_size);
	pr_info(TAG ": ILM: src=0x%x dst=0x%08x len=0x%x\n",
		pl.ilm_off, pl.ilm_addr, pl.ilm_len);
	pr_info(TAG ": DLM: src=0x%x dst=0x%08x len=0x%x\n",
		pl.dlm_off, pl.dlm_addr, pl.dlm_len);
	pr_info(TAG ": checksum got=0x%08x want=0x%08x %s; frames=%u+%u\n",
		pl.crc_got, pl.crc_want, pl.crc_ok ? "OK" : "BAD",
		DIV_ROUND_UP(pl.ilm_len + 1, NVT_DL_CHUNK),
		DIV_ROUND_UP(pl.dlm_len + 1, NVT_DL_CHUNK));
	pr_info(TAG ": header CRC ILM=0x%08x DLM=0x%08x (mode 2/3/4 golden)\n",
		pl.hdr_ilm_crc, pl.hdr_dlm_crc);
	pr_info(TAG ": E5 image cascade_2nd_header_info=%d (payload[0x20]=0x%02x)%s\n",
		(buf[pl.img_off + 0x20] & 0x02) >> 1, buf[pl.img_off + 0x20],
		(buf[pl.img_off + 0x20] & 0x02) ?
			": vendor DOES run 0x1fc925=0x56 before the data phase" : "");

	if ((u64)pl.ilm_off + pl.ilm_len + 1 > pl.img_len ||
	    (u64)pl.dlm_off + pl.dlm_len + 1 > pl.img_len ||
	    !pl.write_size) {
		pr_err(TAG ": image ranges invalid\n");
		ret = -EINVAL;
		goto out;
	}
	if (!pl.crc_ok) {
		pr_err(TAG ": image checksum mismatch, refusing to write\n");
		ret = -EIO;
		goto out;
	}
	if (pl.write_size < pl.img_len)
		pr_warn(TAG ": write_size 0x%x < img_len 0x%x (tail tag block)\n",
			pl.write_size, pl.img_len);

	if (dry_run) {
		pr_info(TAG ": dry_run=1: nothing written (do_download=1 dry_run=0 to write)\n");
		ret = 0;
		goto out;
	}

	/*
	 * start_mode=4: vendor nvt_download_firmware_hw_crc() verbatim, with
	 * its own 3-attempt loop and its own 0x69 + 5 ms.  Everything below is
	 * the old sequence, kept as a control for modes 0..3.
	 */
	if (start_mode == 4) {
		ret = nvt_download_vendor_hw_crc(tp, &pl, buf + pl.img_off);
		if (!ret)
			nvt_verify(tp);
		goto out;
	}

	/* C16 + vendor nvt_bootloader_reset_noflash(): eng reset, then 0x69 */
	ret = nvt_eng_reset_dl(tp);
	if (ret) {
		nvt_report_last(tp);
		ret = -EIO;
		goto out;
	}
	pr_info(TAG ": bootloader reset: 0x1FB43E=0x69, mdelay(5)\n");
	ret = nvt_write_addr(tp, NVT_HW_REG_RST, NVT_BOOTLOADER_RESET);
	if (ret) {
		pr_err(TAG ": bootloader reset failed %d\n", ret);
		nvt_report_last(tp);
		ret = -EIO;
		goto out;
	}
	mdelay(NVT_BL_RESET_WAIT_MS);

	/* vendor Download_Firmware_HW_CRC(): bootloader reset, then bank, then data */
	if (start_mode >= 2) {
		ret = nvt_crc_bank_write(tp, &pl,
					 buf + pl.img_off + pl.ilm_off,
					 buf + pl.img_off + pl.dlm_off,
					 start_mode == 3);
		if (ret) {
			pr_err(TAG ": crc bank write failed %d (chip stays in bootloader)\n",
			       ret);
			nvt_report_last(tp);
			ret = -EIO;
			goto out;
		}
	}

	/* ILM -> DLM, vendor order */
	ret = nvt_auto_copy_enable(tp);
	if (ret)
		goto out;

	ret = nvt_write_partition(tp, pl.ilm_addr, buf + pl.img_off + pl.ilm_off,
				  pl.ilm_len, "ILM");
	if (!ret)
		ret = nvt_write_partition(tp, pl.dlm_addr,
					  buf + pl.img_off + pl.dlm_off,
					  pl.dlm_len, "DLM");
	if (ret) {
		pr_err(TAG ": data phase failed %d (chip stays in bootloader)\n",
		       ret);
		nvt_report_last(tp);
		ret = -EIO;
		goto out;
	}

	if (nvt_auto_copy_wait(tp))
		pr_warn(TAG ": auto_copy wait failed, continuing\n");

	nvt_readback_verify(tp, &pl, buf + pl.img_off + pl.ilm_off,
			    buf + pl.img_off + pl.dlm_off);

	ret = nvt_start_sequence(tp);
	if (ret) {
		pr_err(TAG ": start sequence failed %d\n", ret);
		nvt_report_last(tp);
		ret = -EIO;
		goto out;
	}

	ret = nvt_poll_start(tp);
	if (ret)
		goto out;

	pr_info(TAG ": FW update Success\n");
	nvt_verify(tp);
	ret = 0;

out:
	vfree(buf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* P0: NT36532 touch reports -> input (MT-B, 10 slots) + GPIO9 IRQ     */
/* ------------------------------------------------------------------ */
/*
 * 0x1FB151 high nibble 0xA means the firmware is running.  The vendor
 * driver works without this check, but registering an input device on a
 * chip that is still in the bootloader only produces an empty evdev node,
 * so probe gates input/IRQ on it.
 */
static bool nvt_fw_running(struct opd_tp *tp)
{
	u8 st = 0;
	int ret;

	ret = nvt_read_reg(tp, NVT_FW_STATUS, &st, 1);
	if (ret) {
		dev_err(&tp->spi->dev, TAG ": 0x1fb151 read error %d\n", ret);
		return false;
	}

	dev_info(&tp->spi->dev, TAG ": 0x1fb151=0x%02x -> fw %s\n", st,
		 (st & 0xf0) == 0xa0 ? "running" : "NOT running");
	return (st & 0xf0) == 0xa0;
}

/* vendor nvt_ts_point_data_checksum(): ~sum(buf[1..64]) + 1 == buf[65];
 * with the SPI header stripped that is ~sum(rpt[0..63]) + 1 == rpt[64].
 */
static u8 nvt_point_checksum(const u8 *rpt)
{
	u8 sum = 0;
	int i;

	for (i = 0; i < NVT_POINT_CK_LEN - 1; i++)
		sum += rpt[i];
	return (u8)(~sum + 1);
}

static u32 nvt_scale(u32 v, u32 src_max, u32 dst_max)
{
	if (!src_max)
		return 0;
	if (v > src_max)
		v = src_max;
	return (u32)(((u64)v * dst_max) / src_max);
}

/*
 * raw firmware coordinates -> panel coordinates.  swap first, then mirror,
 * then scale each axis with its own source maximum, so a swapped axis uses
 * the other raw range.
 */
static void nvt_transform_xy(u32 rx, u32 ry, u32 *ox, u32 *oy)
{
	u32 px = rx, py = ry, mx = (u32)raw_max_x, my = (u32)raw_max_y;

	if (swap_xy) {
		u32 t = px;

		px = py;
		py = t;
		t = mx;
		mx = my;
		my = t;
	}
	if (invert_x)
		px = px > mx ? 0 : mx - px;
	if (invert_y)
		py = py > my ? 0 : my - py;

	*ox = nvt_scale(px, mx, (u32)max_x);
	*oy = nvt_scale(py, my, (u32)max_y);
}

/*
 * Threaded handler (IRQF_ONESHOT): all SPI traffic happens here, in process
 * context, under tp->lock.  One 110-byte frame = one CS assertion.
 */
static irqreturn_t opd_tp_irq_thread(int irq, void *dev_id)
{
	struct opd_tp *tp = dev_id;
	struct device *dev = &tp->spi->dev;
	struct input_dev *idev = tp->input;
	u8 rpt[NVT_POINT_DATA_LEN];
	u8 ck;
	int i, fingers = 0, ret;

	if (!idev)
		return IRQ_HANDLED;

	tp->irq_count++;

	mutex_lock(&tp->lock);
	ret = nvt_read_reg(tp, NVT_EVENT_BUF_ADDR, rpt, sizeof(rpt));
	mutex_unlock(&tp->lock);
	if (ret) {
		dev_err_ratelimited(dev, TAG ": report read failed %d (irq %u)\n",
				    ret, tp->irq_count);
		return IRQ_HANDLED;
	}
	tp->reports++;

	ck = nvt_point_checksum(rpt);
	if (ck != rpt[NVT_POINT_CK_LEN - 1]) {
		tp->csum_errors++;
		dev_err_ratelimited(dev,
				    TAG ": checksum 0x%02x != 0x%02x (#%u, %u bad)\n",
				    ck, rpt[NVT_POINT_CK_LEN - 1],
				    tp->reports, tp->csum_errors);
		if (verbose)
			dev_info(dev, TAG ": csum-bad raw %*phN\n",
				 NVT_POINT_DATA_LEN, rpt);
		if (check_csum)
			return IRQ_HANDLED;
	}

	/* vendor nvt_wdt_fw_recovery(): the first 6 bytes become 0xFD/0xFE */
	if (rpt[0] == 0xfd || rpt[0] == 0xfe) {
		bool wdt = true;

		for (i = 0; i < 6; i++)
			if (rpt[i] != 0xfd && rpt[i] != 0xfe)
				wdt = false;
		if (wdt) {
			dev_warn_ratelimited(dev,
					     TAG ": fw watchdog/reset pattern 0x%02x\n",
					     rpt[0]);
			return IRQ_HANDLED;
		}
	}

	for (i = 0; i < NVT_MT_MAX; i++) {
		const u8 *p = rpt + 6 * i;
		u32 id = p[0] >> 3;
		u32 st = p[0] & 0x07;
		u32 rx, ry, w, pr, x, y;

		/* 1 = finger down (enter), 2 = moving */
		if (!id || id > NVT_MT_MAX || (st != 0x01 && st != 0x02))
			continue;

		rx = ((u32)p[1] << 8) | p[2];
		ry = ((u32)p[3] << 8) | p[4];
		if (rx > (u32)raw_max_x || ry > (u32)raw_max_y)
			continue;

		w = p[5] ? p[5] : 1;
		pr = rpt[98 + i] ? rpt[98 + i] : 1;
		nvt_transform_xy(rx, ry, &x, &y);

		if (verbose && tp->reports <= NVT_VERBOSE_REPORTS)
			dev_info(dev,
				 TAG ": pt%d id=%u st=%u raw=(%u,%u) panel=(%u,%u) w=%u p=%u\n",
				 i, id, st, rx, ry, x, y, w, pr);

		input_mt_slot(idev, id - 1);
		input_mt_report_slot_state(idev, MT_TOOL_FINGER, true);
		input_report_abs(idev, ABS_MT_POSITION_X, x);
		input_report_abs(idev, ABS_MT_POSITION_Y, y);
		input_report_abs(idev, ABS_MT_TOUCH_MAJOR, w);
		input_report_abs(idev, ABS_MT_PRESSURE, pr);
		fingers++;
	}

	/* INPUT_MT_DROP_UNUSED releases every slot that did not appear in this
	 * frame; input_mt_sync_frame() also reports BTN_TOUCH/ABS_X/ABS_Y.
	 */
	input_mt_sync_frame(idev);
	input_sync(idev);

	if (verbose && tp->reports <= NVT_VERBOSE_REPORTS)
		dev_info(dev, TAG ": frame #%u: %d finger(s), status=0x%02x\n",
			 tp->reports, fingers, rpt[0] & 0x07);

	return IRQ_HANDLED;
}

/* GPIO9: the DTB keeps the vendor property novatek,irq-gpio */
static int opd_tp_irq_setup(struct opd_tp *tp)
{
	struct device *dev = &tp->spi->dev;
	unsigned long flags = IRQF_ONESHOT | IRQF_NO_AUTOEN;
	struct gpio_desc *desc;
	u8 rpt[NVT_POINT_DATA_LEN] = { 0 };
	int irq, ret;

	if (irq_gpio >= 0) {
		ret = devm_gpio_request_one(dev, irq_gpio, GPIOF_IN,
					    NVT_IRQ_NAME);
		if (ret) {
			dev_err(dev, TAG ": gpio%d request failed %d\n",
				irq_gpio, ret);
			return ret;
		}
		desc = gpio_to_desc(irq_gpio);
		if (!desc) {
			dev_err(dev, TAG ": irq_gpio=%d is not a valid global GPIO\n",
				irq_gpio);
			return -EINVAL;
		}
	} else {
		/* matches "novatek,irq-gpios" then the legacy "novatek,irq-gpio" */
		desc = devm_gpiod_get_index(dev, "novatek,irq", 0, GPIOD_IN);
		if (IS_ERR(desc)) {
			dev_err(dev,
				TAG ": DT has no usable novatek,irq-gpio (%ld); pass irq_gpio=N\n",
				PTR_ERR(desc));
			return PTR_ERR(desc);
		}
	}
	tp->irq_gpio_desc = desc;

	irq = gpiod_to_irq(desc);
	if (irq < 0) {
		dev_err(dev, TAG ": gpiod_to_irq failed %d (no gpio irqchip?)\n",
			irq);
		return irq;
	}

	switch (irq_type) {
	case 1:
		flags |= IRQF_TRIGGER_RISING;
		break;
	case 2:
		flags |= IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING;
		break;
	case 3:
		flags |= IRQF_TRIGGER_LOW;
		break;
	case 4:
		flags |= IRQF_TRIGGER_HIGH;
		break;
	case 0:
	default:
		flags |= IRQF_TRIGGER_FALLING;
		break;
	}

	ret = devm_request_threaded_irq(dev, irq, NULL, opd_tp_irq_thread,
					flags, NVT_IRQ_NAME, tp);
	if (ret) {
		dev_err(dev, TAG ": request_threaded_irq(%d, flags=0x%lx) failed %d\n",
			irq, flags, ret);
		return ret;
	}

	tp->irq = irq;
	tp->irq_requested = true;

	/* Drop whatever the chip latched during the download before enabling:
	 * a level interrupt would otherwise fire immediately on a stale frame.
	 */
	if (irq_drain) {
		mutex_lock(&tp->lock);
		ret = nvt_read_reg(tp, NVT_EVENT_BUF_ADDR, rpt, sizeof(rpt));
		mutex_unlock(&tp->lock);
		dev_info(dev, TAG ": irq drain: %s, b0=0x%02x b1=0x%02x\n",
			 ret ? "read error" : "ok", rpt[0], rpt[1]);
	}

	enable_irq(irq);
	dev_info(dev, TAG ": irq %d requested (GPIO%d, type=%d) and enabled\n",
		 irq, irq_gpio >= 0 ? irq_gpio : 9, irq_type);
	return 0;
}

static int opd_tp_input_register(struct opd_tp *tp)
{
	struct device *dev = &tp->spi->dev;
	struct input_dev *idev;
	int ret;

	idev = devm_input_allocate_device(dev);
	if (!idev) {
		dev_err(dev, TAG ": input_allocate_device failed\n");
		return -ENOMEM;
	}

	idev->name = "NVTCapacitive";
	idev->phys = "opd-touch-p1/input0";
	idev->id.bustype = BUS_SPI;
	idev->id.vendor = 0x0603;
	idev->id.product = 0x3653;
	idev->id.version = 0x0100;
	idev->dev.parent = dev;

	__set_bit(INPUT_PROP_DIRECT, idev->propbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(EV_KEY, idev->evbit);
	__set_bit(BTN_TOUCH, idev->keybit);

	input_set_abs_params(idev, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(idev, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(idev, ABS_X, 0, max_x, 0, 0);
	input_set_abs_params(idev, ABS_Y, 0, max_y, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_PRESSURE, 0, 255, 0, 0);

	ret = input_mt_init_slots(idev, NVT_MT_MAX,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret) {
		dev_err(dev, TAG ": input_mt_init_slots failed %d\n", ret);
		return ret;
	}

	ret = input_register_device(idev);
	if (ret) {
		dev_err(dev, TAG ": input_register_device failed %d\n", ret);
		return ret;
	}
	tp->input = idev;
	tp->input_registered = true;

	dev_info(dev,
		 TAG ": input \"%s\" registered: %d MT-B slots, abs %dx%d (raw %dx%d swap=%d invert=%d/%d)\n",
		 idev->name, NVT_MT_MAX, max_x, max_y, raw_max_x, raw_max_y,
		 swap_xy, invert_x, invert_y);
	return 0;
}

/* ------------------------------------------------------------------ */
/* driver                                                              */
/* ------------------------------------------------------------------ */
static const char *opd_start_mode_name(int m)
{
	switch (m) {
	case 0:
		return "legacy: 0x1FB150=0xAE, 0x1FB43E=1";
	case 1:
		return "vendor sw-crc: 0x1FB150=0xAE, BOOT_RDY 1/0";
	case 2:
		return "vendor hw-crc: bank from header, BOOT_RDY 1/0";
	case 3:
		return "vendor hw-crc: bank from CheckSum(), BOOT_RDY 1/0";
	case 4:
		return "vendor hw-crc verbatim: 0x69+5 ms, bank, data, 125860 clear, 125850=0xAE, BOOT_RDY=1+5 ms";
	}
	return "invalid";
}

static int opd_tp_probe(struct spi_device *spi)
{
	struct opd_tp *tp;
	u32 err;
	int ret;

	tp = devm_kzalloc(&spi->dev, sizeof(*tp), GFP_KERNEL);
	if (!tp)
		return -ENOMEM;

	tp->spi = spi;
	mutex_init(&tp->lock);
	spi_set_drvdata(spi, tp);

	tp->pin_rst = (struct pin_bits) {
		.name = "gpio60",
		.mode_reg = 0x0370, .mode_shift = 16,
		.dir_reg = PIO_DIR1, .dir_bit = 28,
		.dout_reg = PIO_DOUT1, .dout_bit = 28,
		.dout_set = PIO_DOUT1_SET, .dout_clr = PIO_DOUT1_CLR,
	};
	tp->pin_avdd = (struct pin_bits) {
		.name = "gpio73",
		.mode_reg = 0x0390, .mode_shift = 4,
		.dir_reg = PIO_DIR2, .dir_bit = 9,
		.dout_reg = PIO_DOUT2, .dout_bit = 9,
		.dout_set = PIO_DOUT2_SET, .dout_clr = PIO_DOUT2_CLR,
	};

	if (reset && !power) {
		pr_err(TAG ": reset=1 needs power=1\n");
		return -EINVAL;
	}
	if (post_reset_ms < 0)
		post_reset_ms = 0;
	if (post_reset_ms > 1000)
		post_reset_ms = 1000;
	if (msg_delay_us < 0)
		msg_delay_us = 0;
	if (msg_delay_us > 20000)
		msg_delay_us = 20000;
	if (start_mode < 0 || start_mode > 4) {
		pr_warn(TAG ": start_mode=%d out of range, using 4\n",
			start_mode);
		start_mode = 4;
	}
	write_bit7 = !!write_bit7;
	crc_len_plus1 = !!crc_len_plus1;
	auto_copy = !!auto_copy;
	eng_reset = !!eng_reset;
	reset_toggle = !!reset_toggle;

	/* P1 experiment knobs */
	if (crc_corrupt < 0 || crc_corrupt > 3) {
		pr_warn(TAG ": crc_corrupt=%d out of range, using 0\n",
			crc_corrupt);
		crc_corrupt = 0;
	}
	if (post_probe_ms < 0)
		post_probe_ms = 0;
	if (post_probe_ms > 2000)
		post_probe_ms = 2000;
	post_probe_aa = !!post_probe_aa;
	post_boot_wait = !!post_boot_wait;
	casc = !!casc;
	if (clear_len < 2)
		clear_len = 2;
	if (clear_len > 7)
		clear_len = 7;
	if (poll_tries < 1)
		poll_tries = 1;
	if (poll_tries > 2000)
		poll_tries = 2000;
	if (poll_interval_ms < 1)
		poll_interval_ms = 1;
	if (poll_interval_ms > 1000)
		poll_interval_ms = 1000;

	/* P0 input/IRQ parameters */
	input_enable = !!input_enable;
	input_force = !!input_force;
	irq_drain = !!irq_drain;
	swap_xy = !!swap_xy;
	invert_x = !!invert_x;
	invert_y = !!invert_y;
	check_csum = !!check_csum;
	if (irq_type < 0 || irq_type > 4) {
		pr_warn(TAG ": irq_type=%d out of range, using 0 (falling)\n",
			irq_type);
		irq_type = 0;
	}
	if (max_x < 1)
		max_x = 1;
	if (max_y < 1)
		max_y = 1;
	if (raw_max_x < 1)
		raw_max_x = 1;
	if (raw_max_y < 1)
		raw_max_y = 1;
	if (irq_gpio < -1)
		irq_gpio = -1;

	/* speed_hz=0 keeps the DT value; anything else is applied before the
	 * first frame so long 1025-byte reads/writes run at the swept clock.
	 */
	if (speed_hz) {
		spi->max_speed_hz = speed_hz;
		ret = spi_setup(spi);
		if (ret) {
			pr_err(TAG ": spi_setup(speed_hz=%u) failed %d\n",
			       speed_hz, ret);
			return ret;
		}
		pr_info(TAG ": speed_hz=%u requested, max_speed_hz now %u%s\n",
			speed_hz, spi->max_speed_hz,
			spi->max_speed_hz != speed_hz ? " (clamped by controller)" : "");
	}

	pr_info(TAG ": probe %s modalias=%s mode=%u max_speed_hz=%u\n",
		dev_name(&spi->dev), spi->modalias, spi->mode,
		spi->max_speed_hz);
	pr_info(TAG ": ===== params: do_download=%d dry_run=%d fw_path=%s =====\n",
		do_download, dry_run, fw_path);
	pr_info(TAG ": ===== power: prep=%d pinmux_prep=%d power=%d reset=%d post_reset_ms=%d msg_delay_us=%d start_mode=%d speed_hz=%u read_id=%d write_bit7=%d crc_len_plus1=%d poll_tries=%d poll_interval_ms=%d auto_copy=%d clear_len=%d eng_reset=%d reset_toggle=%d extra_hdr=%d =====\n",
		prep, pinmux_prep, power, reset, post_reset_ms, msg_delay_us,
		start_mode, speed_hz, read_id, write_bit7, crc_len_plus1,
		poll_tries, poll_interval_ms, auto_copy, clear_len,
		eng_reset, reset_toggle, extra_hdr);
	pr_info(TAG ": ===== start_mode=%d: %s =====\n", start_mode, opd_start_mode_name(start_mode));
	pr_info(TAG ": ===== P1: crc_corrupt=%d post_probe_ms=%d post_probe_aa=%d post_boot_wait=%d casc=%d =====\n",
		crc_corrupt, post_probe_ms, post_probe_aa, post_boot_wait, casc);
	pr_info(TAG ": ===== input: input=%d input_force=%d irq_gpio=%d irq_type=%d irq_drain=%d max=%dx%d raw=%dx%d swap=%d inv=%d/%d check_csum=%d verbose=%d =====\n",
		input_enable, input_force, irq_gpio, irq_type, irq_drain,
		max_x, max_y, raw_max_x, raw_max_y, swap_xy, invert_x,
		invert_y, check_csum, verbose);

	tp->pio = devm_ioremap(&spi->dev, PA_PIO, PIO_SIZE);
	tp->pmif = devm_ioremap(&spi->dev, PA_PMIF, PMIF_MAP_SIZE);
	if (!tp->pio) {
		pr_err(TAG ": PIO ioremap failed\n");
		return -ENOMEM;
	}
	if (!tp->pmif)
		pr_warn(TAG ": PMIF ioremap failed; VTP steps will fail\n");

	tp->tx = devm_kmalloc(&spi->dev, NVT_FRAME_MAX, GFP_KERNEL);
	tp->rx = devm_kmalloc(&spi->dev, NVT_FRAME_MAX, GFP_KERNEL);
	if (!tp->tx || !tp->rx)
		return -ENOMEM;

	/* registered after the ioremaps, so it runs before they are freed */
	ret = devm_add_action_or_reset(&spi->dev, opd_power_cleanup, tp);
	if (ret)
		return ret;

	pr_info(TAG ": 0x10005310=0x%08x gpio12 nibble=%u\n",
		r32(tp->pio, 0x0310), (r32(tp->pio, 0x0310) >> 16) & 0xf);

	if (prep) {
		ret = opd_prep(tp);
		if (ret)
			return ret;
	}
	if (pinmux_prep) {
		ret = opd_pinmux_prep(tp);
		if (ret)
			return ret;
	}

	if (power) {
		err = opd_precondition(tp);
		if (!err)
			err = opd_power_on(tp);
		if (err) {
			pr_err(TAG ": power stage -> error %u%s\n", err,
			       opd_err_name(err));
			return -EIO;
		}
	}

	if (reset) {
		err = opd_reset_release(tp);
		if (err) {
			pr_err(TAG ": reset stage -> error %u%s\n", err,
			       opd_err_name(err));
			return -EIO;
		}
	}

	if (read_id)
		nvt_read_id_early(tp);

	/* C14: always logged after power/reset, before any download */
	nvt_read_enb_casc(tp);

	if (!do_download) {
		pr_info(TAG ": do_download=0: firmware download skipped\n");
		if (input_enable && input_force) {
			pr_warn(TAG ": input_force=1: registering input/IRQ without a download\n");
			ret = opd_tp_input_register(tp);
			if (ret)
				return ret;
			return opd_tp_irq_setup(tp);
		}
		if (input_enable)
			pr_info(TAG ": input skipped: no download (input_force=1 to override)\n");
		return 0;
	}

	ret = nvt_fw_download(tp);
	if (ret)
		return ret;

	pr_info(TAG ": done (rails stay on until remove)\n");

	if (!input_enable) {
		pr_info(TAG ": input=0: input/IRQ not registered\n");
		return 0;
	}

	if (!nvt_fw_running(tp)) {
		if (!input_force) {
			pr_err(TAG ": input NOT registered: firmware is not running (0x1FB151 != 0xA*) and input_force=0\n");
			return 0;
		}
		pr_warn(TAG ": input_force=1: firmware status is not 0xA*, registering anyway\n");
	}

	/* input first, then the IRQ: the handler must never see a NULL input */
	ret = opd_tp_input_register(tp);
	if (ret)
		return ret;
	ret = opd_tp_irq_setup(tp);
	if (ret)
		return ret;

	pr_info(TAG ": touch ready: /dev/input/event* \"NVTCapacitive\" -> evtest\n");
	return 0;
}

static void opd_tp_remove(struct spi_device *spi)
{
	struct opd_tp *tp = spi_get_drvdata(spi);

	pr_info(TAG ": remove %s (power cleanup follows)\n",
		tp ? dev_name(&spi->dev) : "?");
	if (tp && (tp->input_registered || tp->irq_requested))
		pr_info(TAG ": stats: irq=%u reports=%u csum_errors=%u\n",
			tp->irq_count, tp->reports, tp->csum_errors);
}

static const struct of_device_id opd_tp_of_match[] = {
	{ .compatible = "novatek,NVT-ts-spi" },	/* baseline DTB */
	{ .compatible = "NVT-ts-spi" },		/* spi modalias form */
	{ .compatible = "novatek,nf_nt36532" },	/* Android dtbo overlay */
	{ }
};
MODULE_DEVICE_TABLE(of, opd_tp_of_match);

static const struct spi_device_id opd_tp_spi_ids[] = {
	{ "NVT-ts-spi", 0 },
	{ "nf_nt36532", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, opd_tp_spi_ids);

static struct spi_driver opd_tp_driver = {
	.driver = {
		.name = "opd-touch-p1",
		.of_match_table = opd_tp_of_match,
	},
	.id_table = opd_tp_spi_ids,
	.probe = opd_tp_probe,
	.remove = opd_tp_remove,
};
module_spi_driver(opd_tp_driver);

MODULE_AUTHOR("OPD2407 bring-up");
MODULE_DESCRIPTION("OPD2407 NT36532: SPI-core firmware download + NVTCapacitive MT-B input (no DT change); P1 adds E3/E4/E5 jump diagnostics");
MODULE_LICENSE("GPL");
