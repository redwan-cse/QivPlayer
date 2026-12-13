<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I progress

This is the only tracker for Phase 6I. Update it in the same commit as the story it describes.

- Status values: `todo`, `doing`, `done`, `blocked` (say on what), `owner` (what is left needs the
  owner).
- `done` needs a commit and evidence. Evidence is a CI run link, or an excerpt of at most 20 lines,
  for that commit.
- A check that did not run is written as "not run" with the reason. It is never left blank and
  never written as a pass.
- A hosted CI result names the exact commit and is written only after the run has finished.
- If product or test code under a `done` story changes, its evidence is stale. Set the story back to
  `doing`. A later commit that touches only `docs/`, `README.md` and `.agents/` does not make
  hardware evidence stale: prove it with `git diff --stat <gate commit>..HEAD`.
- Never put a token, a key or a credential in this file.

## Checkpoint

A new session reads this first.

| Item | Value |
|---|---|
| Current story | |
| Branch and head commit | |
| Open pull request | |
| Waiting on the owner for | |
| Next step | |

## Baseline (6I.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started (after pull request #27) | | |
| `git status --porcelain` empty | | |
| Earlier uncommitted work found (Play changes or other) and where it went | | |
| Blob hashes of the eleven anchored files equal the plan's | | |
| Reference inventory saved (four commands, counts) | | |
| Host build with warnings as errors | | |
| `~[hw]` tests: cases, assertions, skipped | | |
| clang-tidy | | |
| `tools/ci_linux_check.sh` | | |
| `[hw]` test count from `--list-tests` (expected 90) | | |
| Backup `..\qiv-deps\stage\pre-w1-cb568c0`: four hashes equal the recorded ones | | |
| Live stage `..\qiv-deps\stage\aosp16`: hashes of all files | | |
| `build\guest\bzImage` hash | | |

## Stories

Proof: CI is hosted CI, HW is the hardware gate, OWN needs the owner.

| ID | Story | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|
| 6I.1 | Preflight and baseline | G1 | CI | todo | | |
| 6I.2 | Catalog v2, migration and identity rules | 6I.1 | CI | todo | | |
| 6I.3 | Custom GPU | 6I.2 | CI | todo | | |
| 6I.4 | Guest table rows for Adreno 710 and 530 | 6I.3 | CI | todo | | |
| 6I.5 | Hardware matrices and changed expectations | 6I.4 | CI | todo | | |
| 6I.6 | Documents and decision notes | 6I.5 | review | todo | | |
| G2 | Owner: evidence check, then go for image and hardware | 6I.6, hosted CI green | OWN | owner | | |
| 6I.7 | Candidate image | G2 | HW | todo | | |
| 6I.8 | Hardware gate and UI acceptance | 6I.7 | HW, OWN | todo | | |
| 6I.9 | Close-out | 6I.8 | review | todo | | |
| G3 | Owner: review and merge | 6I.9 | OWN | owner | | |
| Post-merge | Owner: promote the candidate image, take the new backup | G3 | OWN | owner | | |

## Changed expectations

One row for every existing assertion whose expected value changed in this phase. Rule A, B or C is
defined in the plan under "Changed expectations".

| File and line | Test | Old expectation | New expectation | Rule | Commit |
|---|---|---|---|---|---|

## Image record (6I.7)

| File | Live stage before | Candidate after build | Live stage after gate |
|---|---|---|---|
| `system.erofs.img` | | | |
| `vendor.erofs.img` | | | |
| `android-ramdisk.cpio.gz` | | | |
| `userdata.ext4.img` | | | |

Build command, wall time, incremental or clean:

## Hardware gate (6I.8)

Commit under test:

| Filter | Result | Cases | Assertions | Skipped | Seconds |
|---|---|---|---|---|---|

## Blockers
