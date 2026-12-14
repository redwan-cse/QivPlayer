<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Follow-ups that Phase 6I defers on purpose

None of these is part of Phase 6I. Do not start them inside this phase. Add a line when the work
shows a new one.

| # | Item | Where it belongs |
|---|---|---|
| 1 | Report OpenGL ES 3.2 from the image once the renderer backs it with evidence. Today the image reports 3.0, which hides store listings that require 3.1 or 3.2 | 7A.5 story S3.2 (feature flags with evidence) |
| 2 | Vulkan as the default renderer | 7A.5 decision D2, decided at S6.5 |
| 3 | Play certification for a custom build: test Google's device registration with the instance's Google Services Framework id on an isolated instance, and document the result | After 7A.5 S3.6, owner |
| 4 | The notice text shown with device identities, and the owner's record for issue #11 | 7A.5 story S3.6, owner |
| 5 | The Adreno 740 and 840 rows of the guest table use pattern device ids, not the chips' published ids | A later image rebuild, with one source per id |
| 6 | More Low tier devices, each with identifiers checked against the manufacturer's data | Any later catalog change |
| 7 | Android 10 light image with tiers Adreno 530, 640, 650 and the Pixel XL as a catalog device (D19). Opens with the feasibility proof | After Phase 7B |
| 8 | The custom device dialog validates only when settings are saved. Validate at Apply, like the new GPU dialog | Any later UI change |
| 9 | The first-run instance is still named "QivPlayer (Default)". Renaming it is a product choice | Owner |
| 10 | Migration is applied in memory at load and written at the next save. Writing it at first load would make the file match what boots, at the price of writing to instance folders on start | Owner |
| 11 | GL version strings per tier are placeholders in the table's own format, not the vendor's strings | With item 5 |
| 12 | The first-boot wait of `[phase4][hw]` (`host/tests/test_phase4_aosp_boot.cpp:449`) timed out once at 90 s in the 6I gate and left no evidence, because the serial log is written only for the second boot. Write the serial log when this wait times out, report how long the first boot took, and stop the VM before its devices on this path (7A.5 follow-up 18). Do not raise the 90 s to make a gate pass | 7A.5, before the W1 hardware gate. Owner decides |
| 13 | Machine-state comparison for `[phase4][hw]` on `5ad3a38` / `aosp16-6i` (see item 17 of `docs/plans/phase-7a5/FOLLOW-UPS.md`): Series A (machine as-is, Docker Desktop 7 processes + `vmmemWSL` 2,723.7 MiB WS, 5/5 PASS) had `first_boot_sec` median `49.679 s` (48.063–53.569 s), `first_frame_sec` median `5.058 s`, `boot_completed_sec` median `11.138 s`, `total_sec` median `77.764 s`; Series B (D16 quiet: Docker stopped, `wsl --shutdown`, CPU < 10% for 60 s, 10/10 PASS) had `first_boot_sec` median `47.615 s` (46.771–49.539 s), `first_frame_sec` median `5.050 s`, `boot_completed_sec` median `11.170 s`, `total_sec` median `76.972 s`. Idle Docker + WSL2 added ~2.1 s to `first_boot_sec` and did not alone explain the 90 s timeout; Windows Event Logs showed Automatic Maintenance (`02:36:09–02:37:19`) and Windows Modules Installer (`02:35:27–02:37:57`) active across the failed filter 27 window (`02:36:38–02:38:10`). Pause Windows Update / Automatic Maintenance before long hardware gate runs | 7A.5 hardware-gate runbook / owner |
