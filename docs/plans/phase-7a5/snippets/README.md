<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Longer examples for the Phase 7A.5 plan

These files are examples. None of them was built or run. Check every path, option and command
against the repository before you use one, and move it to its real location when you do.

| File | Story | Goes to |
|---|---|---|
| `hardening.fragment` | S3.3 | `guest/kernel/configs/`, split into a hardening and a shipping fragment |
| `fuzz-nightly.yml` | S5.1 | `.github/workflows/fuzz-nightly.yml`, after every `REPLACE_` value is resolved |
| `run_hw_nightly.ps1` | S5.2 | `tools/run_hw_nightly.ps1` |

Delete this directory in the close-out pull request (S6.5) once each example has a real counterpart.
