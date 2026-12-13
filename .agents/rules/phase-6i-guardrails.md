<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I guardrails

These rules apply to all Phase 6I work in this repository. The plan is
`docs/plans/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog.md`. The stories are in
`docs/plans/phase-6i/STORIES.md`. The tracker is `docs/plans/phase-6i/PROGRESS.md`.
`.agents/rules/phase-7a5-guardrails.md` stays in force. Where the two differ, this file wins for
Phase 6I.

## Follow the plan

- The plan is approved. Do not write a replacement plan, do not reorder the stories, do not merge
  two stories into one commit, and do not add a story.
- Scope is closed. Anything that is not in a story's "Do" list is out. A good idea that is out of
  scope goes into `docs/plans/phase-6i/FOLLOW-UPS.md` as one line, and nowhere else.
- The data in the plan is binding: the three GPU presets, the eight device presets, the migration
  map, the default identity, the two guest table rows, the hardware matrix rows, the ports and the
  markers. Do not change a value because another one looks better. If a value is wrong, stop and
  report.
- The code blocks are examples. The two catalog files and the guest table in
  `docs/plans/phase-6i/snippets/` were compiled and checked outside the repository, the rest was
  not compiled at all. Intent, order and the done-when lists are binding. Getting the code right
  against the real source is your job.
- A `decided` row in `docs/plans/phase-6i/DECISIONS.md` is never reopened. A `default` row is never
  changed by you.
- When the plan and the source disagree: if only an anchor moved (a line number, a variable name),
  follow the source and note it in `PROGRESS.md`. If the disagreement changes a rule, a value or a
  gate, stop and report before you write code.

## Authority

- Implementing an approved story is authorised. Merging, releasing, changing repository settings and
  everything marked OWNER are not.
- Never push to `main`. Never merge a pull request. Never force-push. Never delete a remote branch.
- Never assign work to GitHub Copilot and never create Copilot branches.
- Do not create, close, edit or relabel GitHub issues. Use `Refs #11` in commits. Never write
  `Closes #11`: this phase does not close it.
- The image build and the hardware session need the owner's go for the exact head commit (gate
  G2). The go is used once. A new head needs a new go.
- Promotion of the candidate image into the live stage directory is an OWNER step after the merge.

## Host safety

- Never write to `..\qiv-deps\stage\aosp16` during this phase. Never pass it to `--stage-dir`.
  Never set `OVERWRITE_USERDATA`.
- Never write to `..\qiv-deps\stage\pre-w1-cb568c0`. It is the rollback source.
- Never touch `%LOCALAPPDATA%\QivPlayer\instances\*`, and never start, stop or attach to a
  `qivplayer.exe` the owner started. If one is running when a hardware step is due, write "not run"
  and stop.
- Hardware tests use isolated userdata and a private loopback ADB server, as in 7A.5.
- Reading and hashing files is always allowed.

## Evidence

- A claim of PASS names the commit, the command and the result. No commit, no claim.
- A check that did not run is "not run". A skipped test is "skipped". Neither is a pass.
- Never weaken an assertion, raise a threshold, lengthen a timeout, add a skip, remove a matrix row
  or delete a test to get green.
- An existing expectation may change only under rule A or rule B of the plan ("Changed
  expectations"), and every such change is listed in `PROGRESS.md` and in the pull request.
  Anything else is rule C: stop and report.
- The hardware gate counts only when all 43 non-soak filters ran on one commit against the
  candidate image, with no skip outside the D16 allow-list.

## Project invariants

- Builds stay clean: `/W4 /WX` with 0 warnings, clang-tidy with 0 warnings, `tools/check_hygiene.py`
  and `tools/ci_linux_check.sh` green.
- New files under `host/` start with the PolyForm SPDX line. Scripts are LF.
- Never hand-edit files under `common/generated/`. This phase does not need to.
- No third-party commercial emulator brand names in code, tests or documents.
- The GPU presets stay identity-only: no preset changes the renderer, a limit, a feature flag or an
  extension list.

## Working style

- One story at a time, test first, one commit per story (plus tracker updates).
- Commits: `type(scope): subject`, with `Refs #11` in the body.
- After three failed hypotheses on the same failure, stop and report instead of stacking patches.
