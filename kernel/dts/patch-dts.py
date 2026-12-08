#!/usr/bin/env python3
"""Build the r216 dual-camera DTB from the frozen r215 source.

Changes against base/opd2407-r215.dts:

  1. SENINF exposes four graph ports / pads:
       port@0 sink   <- rear  sensor (CSI port 2)
       port@1 sink   <- front sensor (CSI port 0)
       port@2 source -> camsv@1a101000 (id 1 / cam-mux 8)
       port@3 source -> camsv@1a100000 (id 0 / cam-mux 0)
  2. The front sensor endpoint gets its phandle and remote-endpoint.
  3. Add camsv@1a100000 (LARB14, IOMMU 0x1c0/0x1c1, CAMSV_A clock).
  4. Give each CAMSV its larb/sub-common base and mark only the rear one
     as owning the VCM (mediatek,autofocus).
  5. Add the 288 MHz link frequency used by the 8 MP mode.
  6. Describe the mounting orientation of both sensors so libcamera can tell
     the rear and front modules apart.
  7. r220: drop larb13/larb14 from the MDP IOMMU's larb list.  Those two
     larbs already belong to the DISP IOMMU master; the component core
     refuses to bind one component to two masters, so the MDP master never
     came up and larb29 kept a NULL mmu pointer (oops on resume).

Phandles 0x86..0x8a are free in the r215 DTB.
"""
import pathlib
import subprocess

HERE = pathlib.Path(__file__).resolve().parent
BASE = HERE / "base" / "opd2407-r215.dts"
DTS = HERE / "opd2407-frontrear.dts"
DTB = HERE / "opd2407-frontrear.dtb"

PH_FLASH_PWM = "0x5e"
PH_FLASH_PINS = "0x5f"

PH_FRONT_EP = "0x86"
PH_SENINF_FRONT_IN = "0x87"
PH_SENINF_FRONT_OUT = "0x88"
PH_CAMSV_C_EP = "0x89"
PH_CAMSV_C = "0x8a"
PH_CAMSV_B = "0x6e"


# r238: the dunhuang flashlight needs the generic PWM block (PWM v3 layout,
# same as mt6991) and its two pins.  GPIO16 is ENF, GPIO120 is ENM: GPIO low
# selects torch, GPIO high selects flash, and the pin is muxed to PWM1 while
# the LED is on.
PWM_NODE = """\t\tpwm@11008000 {
\t\t\tcompatible = "mediatek,mt6991-pwm";
\t\t\treg = <0x00 0x11008000 0x00 0x1000>;
\t\t\tinterrupts = <0x00 0x100 0x04 0x00>;
\t\t\tclocks = <0x34 0x33>, <0x45 0x05>, <0x45 0x06>, <0x45 0x07>, <0x45 0x08>, <0x45 0x09>;
\t\t\tclock-names = "top", "main", "pwm1", "pwm2", "pwm3", "pwm4";
\t\t\t#pwm-cells = <0x02>;
\t\t\tstatus = "okay";
\t\t\tphandle = <0x5e>;
\t\t};

"""

FLASH_NODE = """\tflashlights {
\t\tcompatible = "oplus,flashlights-dunhuang";
\t\tpinctrl-names = "default", "pwm";
\t\tpinctrl-0 = <&flash_default>;
\t\tpinctrl-1 = <&flash_pwm>;
\t\tgpios = <0x16 0x10 0x00>, <0x16 0x78 0x00>;
\t\tgpio-names = "enf", "enm";
\t\tpwms = <0x5e 0x01 0x963d>;
\t\tstatus = "okay";
\t};

"""

FLASH_PINS = """\t\t\tflash_default: flash-default {
\t\t\t\tphandle = <0x5f>;

\t\t\t\tpins {
\t\t\t\t\tpinmux = <0x1000 0x7800>;
\t\t\t\t\toutput-low;
\t\t\t\t};
\t\t\t};

\t\t\tflash_pwm: flash-pwm {
\t\t\t\tpins {
\t\t\t\t\tpinmux = <0x7801>;
\t\t\t\t};
\t\t\t};

"""

REAR_LINK = """\t\t\t\t\tlink-frequencies = <0x00 0x4c4b400 0x00 0xbebc200>;"""
REAR_LINK_NEW = ("\t\t\t\t\tlink-frequencies = <0x00 0x4c4b400 0x00 0xbebc200\n"
                 "\t\t\t\t\t\t0x00 0x112a8800>;")

REAR_ORIENTATION_OLD = "\t\t\t\tlens-focus = <0x85>;"
REAR_ORIENTATION_NEW = (REAR_ORIENTATION_OLD + "\n"
                        "\t\t\t\torientation = <0x01>;\n"
                        "\t\t\t\trotation = <0x00>;")

FRONT_ORIENTATION_OLD = "\t\t\t\tpinctrl-0 = <0x67 0x69>;"
FRONT_ORIENTATION_NEW = (FRONT_ORIENTATION_OLD + "\n"
                         "\t\t\t\torientation = <0x00>;\n"
                         "\t\t\t\trotation = <0x00>;")

FRONT_EP_OLD = """\t\t\t\t\tendpoint {
\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03 0x04>;
\t\t\t\t\t\tlink-frequencies = <0x00 0x4c4b400 0x00 0xbebc200>;
\t\t\t\t\t};"""
FRONT_EP_NEW = f"""\t\t\t\t\tendpoint {{
\t\t\t\t\t\tphandle = <{PH_FRONT_EP}>;
\t\t\t\t\t\tremote-endpoint = <{PH_SENINF_FRONT_IN}>;
\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03 0x04>;
\t\t\t\t\t\tlink-frequencies = <0x00 0x4c4b400 0x00 0xbebc200
\t\t\t\t\t\t\t0x00 0x112a8800>;
\t\t\t\t\t}};"""

SENINF_PORTS_OLD = """\t\t\t\tport@0 {
\t\t\t\t\treg = <0x00>;

\t\t\t\t\tendpoint {
\t\t\t\t\t\tphandle = <0x79>;
\t\t\t\t\t\tremote-endpoint = <0x72>;
\t\t\t\t\t};
\t\t\t\t};

\t\t\t\tport@1 {
\t\t\t\t\treg = <0x01>;

\t\t\t\t\tendpoint {
\t\t\t\t\t\tphandle = <0x7a>;
\t\t\t\t\t\tremote-endpoint = <0x7b>;
\t\t\t\t\t};
\t\t\t\t};"""

SENINF_PORTS_NEW = f"""\t\t\t\tport@0 {{
\t\t\t\t\treg = <0x00>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tphandle = <0x79>;
\t\t\t\t\t\tremote-endpoint = <0x72>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@1 {{
\t\t\t\t\treg = <0x01>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tphandle = <{PH_SENINF_FRONT_IN}>;
\t\t\t\t\t\tremote-endpoint = <{PH_FRONT_EP}>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@2 {{
\t\t\t\t\treg = <0x02>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tphandle = <0x7a>;
\t\t\t\t\t\tremote-endpoint = <0x7b>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@3 {{
\t\t\t\t\treg = <0x03>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tphandle = <{PH_SENINF_FRONT_OUT}>;
\t\t\t\t\t\tremote-endpoint = <{PH_CAMSV_C_EP}>;
\t\t\t\t\t}};
\t\t\t\t}};"""

CAMSV_B_OLD = """\t\tcamsv@1a101000 {
\t\t\tcompatible = "mediatek,mt6897-camsv";
\t\t\treg = <0x00 0x1a101000 0x00 0x1000 0x00 0x1a111000 0x00 0x1000 0x00 0x1a121000 0x00 0x1000 0x00 0x1a109000 0x00 0x1000 0x00 0x1a119000 0x00 0x1000 0x00 0x1a129000 0x00 0x1000>;
\t\t\treg-names = "base", "dma", "scq", "inner-base", "inner-dma", "inner-scq";
\t\t\tmediatek,camsv-id = <0x01>;"""

CAMSV_C = f"""\t\tcamsv@1a102000 {{
\t\t\tcompatible = "mediatek,mt6897-camsv";
\t\t\treg = <0x00 0x1a102000 0x00 0x1000 0x00 0x1a112000 0x00 0x1000 0x00 0x1a122000 0x00 0x1000 0x00 0x1a10a000 0x00 0x1000 0x00 0x1a11a000 0x00 0x1000 0x00 0x1a12a000 0x00 0x1000>;
\t\t\treg-names = "base", "dma", "scq", "inner-base", "inner-dma", "inner-scq";
\t\t\tmediatek,camsv-id = <0x02>;
\t\t\tmediatek,larb-phys = <0x1a004000>;
\t\t\tmediatek,subcomm-phys = <0x1a006000>;
\t\t\tinterrupts = <0x00 0x20d 0x04 0x00 0x00 0x20e 0x04 0x00 0x00 0x20f 0x04 0x00 0x00 0x21b 0x04 0x00>;
\t\t\tinterrupt-names = "done", "err", "sof", "cq";
\t\t\tclocks = <0x6a 0x04 0x6a 0x0b 0x6a 0x1a 0x34 0x50 0x34 0x51>;
\t\t\tclock-names = "cam", "camsv-top", "camsv-a", "top-cam", "top-camtm";
\t\t\tpower-domains = <0x2d 0x11>;
\t\t\tiommus = <0x56 0x3a0 0x56 0x3a4>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{PH_CAMSV_C}>;

\t\t\tport {{

\t\t\t\tendpoint {{
\t\t\t\t\tphandle = <{PH_CAMSV_C_EP}>;
\t\t\t\t\tremote-endpoint = <{PH_SENINF_FRONT_OUT}>;
\t\t\t\t}};
\t\t\t}};
\t\t}};

"""

MDP_LARBS_OLD = "\t\t\tmediatek,larbs = <0x54 0x55 0x77 0x75 0x76>;"
MDP_LARBS_NEW = "\t\t\tmediatek,larbs = <0x54 0x55 0x77>;"

# --- MT6897 LVTS thermal zones -------------------------------------------
#
# Three root-level LVTS providers (phandles 0x8b/0x8c/0x8d) and a root-level
# thermal-zones node with all 30 CPU/GPU/MCU sensors.  The AP provider has no
# interrupts (the vendor reboot WA forbids requesting IRQ 264), so its zones
# are polled every second.  gpu@13000000 becomes cooling device 0x8e; the CPU
# clusters reuse their existing CPU phandles (0x02/0x06/0x09).

PH_LVTS_MCU = "0x8b"
PH_LVTS_AP = "0x8c"
PH_LVTS_GPU = "0x8d"
PH_GPU_CDEV = "0x8e"

COOLING_TEMPS = (75000, 85000, 95000)
CRITICAL_TEMP = 119000

# MCU dt_id -> (cooling device phandle, states at 75/85/95 C)
MCU_COOLING = {}
for dt_id in (4, 5, 9, 10):
    MCU_COOLING[dt_id] = ("0x02", (2, 7, 12))
for dt_id in (0, 1, 2, 3, 6, 7):
    MCU_COOLING[dt_id] = ("0x06", (6, 13, 20))
for dt_id in (12, 13):
    MCU_COOLING[dt_id] = ("0x09", (7, 14, 21))

# GPU (TS9) dt_id -> (cooling device phandle, states at 75/85/95 C)
GPU_COOLING = {0: (PH_GPU_CDEV, (10, 22, 34)),
               1: (PH_GPU_CDEV, (10, 22, 34))}

# Thermal zone node names (also the zone type shown to userspace).
MCU_ZONE_NAMES = (
    "cpu-medium-core4-1", "cpu-medium-core4-2",
    "cpu-medium-core5-1", "cpu-medium-core5-2",
    "cpu-little-core2", "cpu-little-core3",
    "cpu-medium-core6-1", "cpu-medium-core6-2",
    "cpu-dsu1", "cpu-little-core0", "cpu-little-core1", "cpu-dsu2",
    "cpu-big-core7-1", "cpu-big-core7-2", "cpu-dsu3", "cpu-dsu4",
)
AP_ZONE_NAMES = (
    "soc-top1", "soc-top2", "soc-top3", "soc-top4",
    "soc-bot1", "soc-bot2", "soc-bot3", "soc-bot4",
    "md1", "md2", "md3", "md4",
)
GPU_ZONE_NAMES = ("gpu1", "gpu2")


def build_thermal_nodes():
    """Return the root-level LVTS providers and thermal-zones block."""
    out = []

    def lvts(addr, compat, phandle, irq):
        out.append(f"\tlvts@{addr:x} {{")
        out.append(f'\t\tcompatible = "{compat}";')
        out.append(f"\t\treg = <0x00 {addr:#x} 0x00 0x1000>;")
        if irq is not None:
            out.append(f"\t\tinterrupts = <0x00 {irq:#x} 0x04 0x00>;")
        out.append("\t\t#thermal-sensor-cells = <0x01>;")
        out.append(f"\t\tphandle = <{phandle}>;")
        out.append("\t};")
        out.append("")

    lvts(0x10316000, "mediatek,mt6897-lvts-mcu", PH_LVTS_MCU, 265)
    lvts(0x10315000, "mediatek,mt6897-lvts-ap", PH_LVTS_AP, None)
    lvts(0x13ff0000, "mediatek,mt6897-lvts-gpu", PH_LVTS_GPU, 592)

    # Trip phandles referenced from cooling-maps start above the providers.
    next_trip_ph = [0x100]

    def zone(name, sensor_ph, dt_id, polling, cooling):
        out.append(f"\t\t{name} {{")
        out.append(f"\t\t\tpolling-delay-passive = <0x{polling:x}>;")
        out.append(f"\t\t\tpolling-delay = <0x{polling:x}>;")
        out.append(f"\t\t\tthermal-sensors = <{sensor_ph} 0x{dt_id:x}>;")
        out.append("")
        out.append("\t\t\ttrips {")
        trip_phs = []
        if cooling:
            states = cooling[1]
            for temp, state in zip(COOLING_TEMPS, states):
                ph = next_trip_ph[0]
                next_trip_ph[0] += 1
                trip_phs.append(ph)
                out.append(f"\t\t\t\ttrip-{temp} {{")
                out.append(f"\t\t\t\t\ttemperature = <{temp}>;")
                out.append("\t\t\t\t\thysteresis = <2000>;")
                out.append('\t\t\t\t\ttype = "passive";')
                out.append(f"\t\t\t\t\tphandle = <0x{ph:x}>;")
                out.append("\t\t\t\t};")
        out.append("\t\t\t\tcritical {")
        out.append(f"\t\t\t\t\ttemperature = <{CRITICAL_TEMP}>;")
        out.append("\t\t\t\t\thysteresis = <2000>;")
        out.append('\t\t\t\t\ttype = "critical";')
        out.append("\t\t\t\t};")
        out.append("\t\t\t};")
        if cooling:
            cdev, states = cooling
            out.append("")
            out.append("\t\t\tcooling-maps {")
            for idx, (ph, state) in enumerate(zip(trip_phs, states)):
                out.append(f"\t\t\t\tmap{idx} {{")
                out.append(f"\t\t\t\t\ttrip = <0x{ph:x}>;")
                out.append(f"\t\t\t\t\tcooling-device = <{cdev} 0x{state:x} "
                           f"0x{state:x}>;")
                out.append("\t\t\t\t};")
            out.append("\t\t\t};")
        out.append("\t\t};")
        out.append("")

    out.append("\tthermal-zones {")
    # MCU LVTS (CPU) and GPU LVTS zones poll instead of relying on their
    # interrupt: on this hardware the MCU LVTS IRQ does not fire under load
    # (and the GPU LVTS IRQ never fires at all), so with polling-delay=0 the
    # governor never sees a real temperature and never throttles.  Poll at the
    # same 1000 ms the AP LVTS zones already use.
    for cluster in range(1, 5):
        for sensor in range(4):
            dt_id = (cluster - 1) * 4 + sensor
            zone(MCU_ZONE_NAMES[dt_id], PH_LVTS_MCU, dt_id, 1000,
                 MCU_COOLING.get(dt_id))
    for cluster in range(5, 8):
        for sensor in range(4):
            dt_id = (cluster - 5) * 4 + sensor
            zone(AP_ZONE_NAMES[dt_id], PH_LVTS_AP, dt_id, 1000, None)
    for dt_id in range(2):
        zone(GPU_ZONE_NAMES[dt_id], PH_LVTS_GPU, dt_id, 1000,
             GPU_COOLING.get(dt_id))
    out.append("\t};")
    out.append("")

    return "\n".join(out)


def must_replace(text, old, new, what):
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"{what}: expected 1 match, found {count}")
    return text.replace(old, new)


def main():
    text = BASE.read_text()

    text = must_replace(text, FRONT_EP_OLD, FRONT_EP_NEW, "front endpoint")
    text = must_replace(text, REAR_LINK, REAR_LINK_NEW, "rear link-frequencies")
    text = must_replace(text, REAR_ORIENTATION_OLD, REAR_ORIENTATION_NEW,
                        "rear orientation")
    text = must_replace(text, FRONT_ORIENTATION_OLD, FRONT_ORIENTATION_NEW,
                        "front orientation")
    text = must_replace(text, SENINF_PORTS_OLD, SENINF_PORTS_NEW, "SENINF ports")

    # CAMSV_B gets the per-instance SMI bases and the VCM ownership flag.
    text = must_replace(
        text, CAMSV_B_OLD,
        CAMSV_B_OLD + """
\t\t\tmediatek,larb-phys = <0x1a001000>;
\t\t\tmediatek,subcomm-phys = <0x1a005000>;
\t\t\tmediatek,autofocus;""",
        "camsv B header")

    # MDP IOMMU: keep only the larbs it actually owns.
    text = must_replace(text, MDP_LARBS_OLD, MDP_LARBS_NEW, "mdp iommu larbs")

    # Insert CAMSV_A before CAMSV_B.
    text = must_replace(text, "\t\tcamsv@1a101000 {", CAMSV_C + "\t\tcamsv@1a101000 {",
                        "camsv B insertion point")

    # CPU clusters and the GPU become cooling devices for the LVTS zones.
    for phandle, cluster in (("0x02", 0), ("0x06", 1), ("0x09", 2)):
        old = (f"\t\t\tphandle = <{phandle}>;\n"
               f"\t\t\tperformance-domains = <0x27 0x0{cluster}>;")
        new = (f"\t\t\tphandle = <{phandle}>;\n"
               f"\t\t\t#cooling-cells = <0x02>;\n"
               f"\t\t\tperformance-domains = <0x27 0x0{cluster}>;")
        text = must_replace(text, old, new, f"cpu {phandle} cooling-cells")
    text = must_replace(
        text, "\t\t\toperating-points-v2 = <0x1d>;",
        f"\t\t\tphandle = <{PH_GPU_CDEV}>;\n"
        "\t\t\t#cooling-cells = <0x02>;\n"
        "\t\t\toperating-points-v2 = <0x1d>;",
        "gpu cooling-cells")

    # CPU idle: keep WFI only, no idle-states at all.  The r230 build exposed
    # the PSCI power-down state (arm,psci-suspend-param = <0x00010000>) with
    # the hardware break-even residency, but the firmware rejects CPU_SUSPEND:
    # every CPU kept state1/usage = 0 while state1/rejected grew by 9k-23k per
    # second, so do_idle() retried right after each failed entry.  A retry
    # still pays for a tick-broadcast round trip, a genpd runtime-PM cycle and
    # an SMC, which left 26-45% of the time accounted as idle actually
    # spinning.  Without an idle-state node the PSCI cpuidle driver registers
    # no state and the arch WFI path is used.  Restore a state only once the
    # UEFI PSCI implementation supports power-down (or the MediaTek idle
    # driver is ported).
    text = must_replace(text, "cpuidle.off=1 ", "", "cpuidle.off bootarg")

    # SPMI 2.0: MT6897's arbiter also arbitrates the PMIC interrupts, so the
    # node becomes an interrupt controller with three cells (sid, irq, type)
    # and both SPMI PMICs hang off it.  Without this the controller data falls
    # back to mt8195_spmi (SPMI 1.x, spmi_ver = 0), the RCS IRQ is never taken
    # and every PMIC sub-device runs "without interrupts".  Cell values follow
    # the mainline MT6363/MT6368 bindings; the controller ignores cell 2.
    spmi_irq_old = ("\t\t\tinterrupt-names = \"rcs_irq\";\n"
                    "\t\t\tinterrupt-controller;\n"
                    "\t\t\t#interrupt-cells = <0x01>;\n")
    spmi_irq_new = ("\t\t\tinterrupt-names = \"rcs\";\n"
                    "\t\t\tinterrupt-controller;\n"
                    "\t\t\t#interrupt-cells = <0x03>;\n")
    text = must_replace(text, spmi_irq_old, spmi_irq_new, "SPMI RCS interrupt")

    for compatible, sid, irq in (("mediatek,mt6363", "0x04", "0x40"),
                                 ("mediatek,mt6368", "0x05", "0x30")):
        old = (f"\t\t\t\tcompatible = \"{compatible}\";\n"
               f"\t\t\t\treg = <{sid} 0x00>;\n")
        text = must_replace(text, old,
                            old + f"\t\t\t\tinterrupts = <{sid} {irq} 0x04>;\n",
                            f"{compatible} PMIC interrupt")

    # Keys: PSC group interrupts (vendor mt6363/core.h: 48 PWRKEY, 49 HOMEKEY,
    # 51 PWRKEY_R, 52 HOMEKEY_R).  The order matters: the driver gives wake
    # capability to the first entry only, so the power-key press must be first.
    keys_old = ("\t\t\t\tmt6363keys {\n"
                "\t\t\t\t\tcompatible = \"mediatek,mt6363-keys\";\n")
    keys_new = (keys_old +
                "\t\t\t\t\tinterrupts = <0x30 0x04>, <0x31 0x04>,\n"
                "\t\t\t\t\t\t     <0x33 0x04>, <0x34 0x04>;\n")
    text = must_replace(text, keys_old, keys_new, "mt6363 keys interrupts")

    # PD 9 V for dedicated chargers.  The sink capability list only carried
    # 5 V/2 A, so tcpm could never request a higher fixed PDO even when the
    # source offered one.  Data partners (dock/hub/PC) stay at 5 V through the
    # usb_partner_5v policy in tcpm; this entry only helps a wall charger.
    # 0x2d0c8 = 9000 mV (0xb4 << 10) | 2000 mA (0xc8).
    text = must_replace(text,
                        "\t\t\t\t\tsink-pdos = <0x190c8>;",
                        "\t\t\t\t\tsink-pdos = <0x190c8 0x2d0c8>;",
                        "sink PDO 9 V")

    # r238: generic PWM block + dunhuang flashlight and its pin states.
    text = must_replace(text, "\t\tpwm@1100e000 {", PWM_NODE + "\t\tpwm@1100e000 {",
                        "pwm@11008000 node")
    anchor_flash = ("\tclock-26m {\n"
                    "\t\tcompatible = \"fixed-clock\";\n"
                    "\t\t#clock-cells = <0x00>;\n"
                    "\t\tclock-frequency = <0x18cba80>;\n"
                    "\t\tclock-output-names = \"clk26m\";\n"
                    "\t\tphandle = <0x0a>;\n"
                    "\t};\n\n")
    text = must_replace(text, anchor_flash, anchor_flash + FLASH_NODE,
                        "flashlights node")
    text = must_replace(text, "\t\t\ti2c6-pins {", FLASH_PINS + "\t\t\ti2c6-pins {",
                        "flashlight pinctrl states")

    # Append the root-level LVTS providers and thermal-zones before the
    # final closing brace of the tree.
    root_close = text.rfind("\n};")
    if root_close < 0:
        raise SystemExit("cannot find the root closing brace")
    text = text[:root_close] + "\n\n" + build_thermal_nodes() + text[root_close:]

    DTS.write_text(text)
    subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(DTB), str(DTS)],
                   check=True)
    print(f"wrote {DTS} and {DTB}")


if __name__ == "__main__":
    main()