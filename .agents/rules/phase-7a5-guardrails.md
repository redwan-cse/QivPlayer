<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 guardrails

These rules apply to all Phase 7A.5 work in this repository. The plan is
`docs/plans/2026-12-12-phase-7a5-hardening.md`. The tracker is `docs/plans/phase-7a5/PROGRESS.md`.

## Authority

- Implementing an approved story is authorised. Merging, releasing, changing repository settings and
  running anything marked OWNER are not.
- Never push to `main`. Never merge a pull request. Never force-push. Never delete a remote branch.
- Never recreate `preview.yml` or `release.yml`, never add a workflow that publishes a build, never
  create a tag or a release.
- Never assign work to GitHub Copilot and never create Copilot branches.
- Do not create, close or relabel GitHub issues in bulk. Draft the text and ask.

## Evidence

- A claim of PASS names the commit, the command and the result. No commit, no claim.
- A check that did not run is "not run". A skipped test is "skipped". Neither is a pass.
- Evidence goes stale when the code under it changes. Re-run it on the new commit.
- Never weaken an assertion, raise a threshold, add a skip or delete a test to get green. If a test is
  wrong, say why in the commit that fixes it.
- Hardware numbers must stay inside the project limits: SELinux enforcing with 0 QivPlayer AVC
  denials, idle host CPU below 1.0 percent, 0 HLT exits, 0 presentation CPU readbacks.

## Security

- Fail closed. On malformed or unauthorised guest input, refuse and leave no partial state.
- Never log a ColorBuffer token, a signing key, an ADB key or a credential. Not at any log level.
- Compare secrets in constant time.
- The repository is public. Never put a crashing fuzz input, a full sanitizer report or the steps
  to exploit a bug that is not fixed yet into a commit, a pull request, an issue, a CI log or a
  public artifact. A fixed finding may be committed as a regression input.
- Test-only hooks sit behind one build option that is off in release builds.
- No secrets or keys in the repository or in CI. Paths to keys come from the environment and must
  point outside the repository.
- Tests use disposable userdata and a private loopback ADB server. Never touch
  `%LOCALAPPDATA%\QivPlayer\instances\*`, the staged `userdata.ext4.img`, or a `qivplayer.exe` the
  owner started.

## ABI discipline

- Guest and host change together, in one wave, with the version bump. A mismatched pair must fail
  closed with a clear message.
- Never hand-edit files under `common/generated/`. Change the source and regenerate:
  `common/gfx_proto/` with `tools/gen_gfx_codecs.ps1` and `tools/gen_packet_validator.py`, the Vulkan
  wire with `tools/gen_vk_codecs.py`.
- When the Vulkan opcode table or protocol version changes, update the handshake bytes in the fuzz
  seeds inside `tools/ci_linux_check.sh` in the same commit.
- `QIV_ASG_VERSION` changes whenever the control ring contract changes.

## Project invariants

- Builds stay clean: `/W4 /WX` with 0 warnings, clang-tidy with 0 warnings, `tools/check_hygiene.py`
  and `tools/ci_linux_check.sh` green.
- New files under `host/{app,devices,gfx,input,shell,vmm}` start with the PolyForm SPDX line. Files
  under `guest/kernel/drivers/qiv` use GPL-2.0-only. ABI headers use the dual line. Scripts are LF.
- The product stays free of Google Mobile Services and of GPLv3 code.
- No third-party commercial emulator brand names in code, tests or documents.
- ADB stays on 127.0.0.1 with `ro.adb.secure=1`.

## Working style

- One story at a time, test first. Order is in `PROGRESS.md`.
- Commits: `type(scope): subject`, with `Refs #N` in the body. Use `Closes #N` only in a wave PR
  description, and only when every done-when box for that issue is ticked with evidence.
- Read only the wave file you are working on. Do not load all wave files at once.
- After three failed hypotheses on the same failure, stop and report instead of stacking patches.
