#!/usr/bin/env python3
"""Source-order regression for the OPD UFS BDS hook (not a hardware test)."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

checkpoint = (ROOT / "mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/Checkpoint.c").read_text()
bds = (ROOT / "mu/Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/BootManager.c").read_text()
bds_entry = (ROOT / "mu/Mu_Basecore/MdeModulePkg/Universal/BdsDxe/BdsEntry.c").read_text()

assert "InstallProtocolInterface(&Image,&gDegasUfsBootProtocolGuid" in checkpoint
assert "UfsEnableTest(Gop,FALSE,TRUE)" in checkpoint
assert "CreateEventEx(EVT_NOTIFY_SIGNAL,TPL_CALLBACK,UfsEndOfDxeNotify" not in checkpoint
start = checkpoint.index("STATIC EFI_STATUS EFIAPI UfsBootStart(")
report = checkpoint.index("STATIC EFI_STATUS EFIAPI UfsBootReport(", start)
report_body = checkpoint[report:checkpoint.index("STATIC DEGAS_UFS_BOOT_PROTOCOL mUfsBootProtocol", report)]
assert "return S;" in checkpoint[start:report]
assert "HoldSeconds=EFI_ERROR(Status)?30:10" in report_body
assert "BootWatchdogFeed();" in report_body
assert "MicroSecondDelay(1000000);" in report_body
assert "BOOLEAN PreviousBudgetActive=mBootBudgetActive" in report_body
assert "mBootBudgetActive=PreviousBudgetActive" in report_body
assert "UINT64 HoldStart=GetPerformanceCounter()" in report_body
assert "PreviousBudgetStart+(GetPerformanceCounter()-HoldStart)" in report_body
assert "mUfsBootProtocol={UfsBootStart,UfsBootReport,UfsBootLinux}" in checkpoint
linux = checkpoint.index("STATIC EFI_STATUS EFIAPI UfsBootLinux(")
assert "UfsReadBootB(" in checkpoint[linux:]
assert "LoadImage(FALSE,mCheckpointImage" in checkpoint[linux:]
assert "StartImage(Image" in checkpoint[linux:]
assert "InstallConfigurationTable(&gFdtTableGuid,Dtb)" in checkpoint[linux:]

platform_entry = bds.index("PlatformBootManagerBdsEntry ()")
hook_start = bds.index("mOpdUfsBoot->Start (mOpdUfsBoot)", platform_entry)
secondary_entry = bds.index("DeviceBootManagerBdsEntry ();", hook_start)
assert platform_entry < hook_start < secondary_entry
assert "OPD UFS BDS HOOK %r" in bds

after_console = bds.index("PlatformBootManagerAfterConsole ()")
report_call = bds.index("mOpdUfsBoot->Report (mOpdUfsBoot", after_console)
menu_boot = bds.index("EfiBootManagerBoot (&MenuOption);", after_console)
secondary_after_console = bds.index("DeviceBootManagerAfterConsole ();", after_console)
assert after_console < report_call < menu_boot < secondary_after_console
assert "mOpdUfsBoot->Report (mOpdUfsBoot" not in bds[secondary_after_console:]
boot_call = bds.index("mOpdUfsBoot->BootLinux (mOpdUfsBoot", report_call)
assert report_call < boot_call < menu_boot

bds_entry_call = bds_entry.index("PlatformBootManagerBdsEntry ();", bds_entry.index("BdsEntry ("))
end_of_dxe_call = bds_entry.index("PlatformBootManagerBeforeConsole ();", bds_entry_call)
assert bds_entry_call < end_of_dxe_call

print("PASS: UFS start runs at BDS entry before EndOfDxe; diagnostics replay before the interactive menu, missing hooks are visible, and holds are bounded with watchdog feeds")
