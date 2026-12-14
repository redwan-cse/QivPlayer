<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Longer examples for the Phase 6I plan

The stories in `../STORIES.md` refer to these files. They have the extension `.fragment` so that no
build, lint or analysis job picks them up from this folder.

| File | Used by | Status |
|---|---|---|
| `device_presets.hpp.fragment` | 6I.2: becomes `host/app/device_presets.hpp`, byte for byte | compiled and checked |
| `device_presets.cpp.fragment` | 6I.2: becomes `host/app/device_presets.cpp`, byte for byte | compiled and checked |
| `qiv_gpu_identity_table.fragment` | 6I.4: replaces one function in `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` (copy from the marked line) | compiled and checked as part of the whole header |
| `test_phase6i_unit.cpp.fragment` | 6I.2 to 6I.4: becomes `host/tests/test_phase6i_unit.cpp` | first four cases compiled and run against a small stand-in for Catch2. The other four cases passed a syntax check only, against stand-in headers that copy the names of `main` at `3efa9d1` |
| `selfcheck.cpp.fragment` | nobody: it is the record of what was checked | compiled and run |
| `GPU_TIERS_AND_DEVICES.md.fragment` | 6I.6: becomes `docs/GPU_TIERS_AND_DEVICES.md` | text |

## What "compiled and checked" means

Outside the repository, with GCC 14.2 on Linux:

```text
g++ -std=c++23 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wold-style-cast -Werror
```

- `device_presets.cpp`, the complete guest header with the new table, and `selfcheck.cpp` built
  with no warning. The program ran 433 checks with 0 failures: the catalog, the two migration
  maps (including that mapping twice changes nothing), the identity rules, the kernel command-line
  fragments the tests expect, and the six guest table rows.
- Five deliberate mistakes were then made, one at a time, and each one was caught: `adreno_540`
  mapped to the default tier, the Adreno 710 guest row removed, a Custom GPU accepted without
  validation, the neutral device id kept by the migration, and the default GPU id changed.
- The first four test cases of `test_phase6i_unit.cpp` ran with 429 checks and 0 failures.

Nothing here was built with clang-cl, with the project's warning set, against Catch2, or against
the repository. `/W4 /WX` and clang-tidy may ask for small changes. Make them without changing a
value or a rule.

## When you copy `test_phase6i_unit.cpp.fragment`

- Story 6I.2 takes every case except `[phase6i][custom_gpu]` and `[phase6i][guest_table]`.
  Story 6I.3 adds the first of those, story 6I.4 the second.
- Remove the three guide comments: the two lines that start with `// Story 6I.` and the line that
  starts with `// ---- The cases below need the Windows host build`.
- The helpers `TempDir`, `write_text_file` and `read_repo_file` repeat what
  `host/tests/test_phase6f_unit.cpp` has. If the test folder has a shared helper header by then,
  use it.

## Optional cross-check in WSL2

After story 6I.4, from the repository root. It needs a g++ that knows `-std=c++23`:

```bash
g++ -std=c++23 -Wall -Wextra -Werror -I host -I guest/android \
    host/app/device_presets.cpp -x c++ docs/plans/phase-6i/snippets/selfcheck.cpp.fragment \
    -o /tmp/qiv_6i_selfcheck && /tmp/qiv_6i_selfcheck
```

Expected last line: `433 checks, 0 failed`. This is a convenience. The gates are the Catch2 tests.
