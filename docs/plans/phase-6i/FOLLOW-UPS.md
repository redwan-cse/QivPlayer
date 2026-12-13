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
