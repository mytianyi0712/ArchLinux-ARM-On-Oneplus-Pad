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

PH_FRONT_EP = "0x86"
PH_SENINF_FRONT_IN = "0x87"
PH_SENINF_FRONT_OUT = "0x88"
PH_CAMSV_C_EP = "0x89"
PH_CAMSV_C = "0x8a"
PH_CAMSV_B = "0x6e"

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

    DTS.write_text(text)
    subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(DTB), str(DTS)],
                   check=True)
    print(f"wrote {DTS} and {DTB}")


if __name__ == "__main__":
    main()