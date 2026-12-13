<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 progress

This is the only tracker for Phase 7A.5. Update it in the same commit as the story it describes.

- Status values: `todo`, `doing`, `done`, `blocked` (say on what), `owner` (what is left needs the
  owner).
- `done` needs a commit and evidence. Evidence is a CI run link, or an excerpt of at most 20 lines,
  for that commit.
- A check that did not run is written as "not run" with the reason. It is never left blank and
  never written as a pass.
- If the code under a `done` story changes, its evidence is stale. Set the story back to `doing`.
- Never put a token, a key, a crashing fuzz input or a full sanitizer report in this file.

## Checkpoint

A new session reads this first.

| Item | Value |
|---|---|
| Current wave | |
| Current story | |
| Branch and head commit | |
| Open pull request | |
| Waiting on the owner for | |
| Next step | |

## Baseline (S0.1)

| Item | Value | Commit |
|---|---|---|
| `main` when the phase started | `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09` | |
| `git status --porcelain` empty | | |
| Windows build | | |
| GPU model and driver version | | |
| `clang-cl --version` | | |
| WSL2 and Docker available | | |
| `gh auth status` | | |
| Host build with warnings as errors | | |
| `~[hw]` tests | | |
| ASan (D15: local compile + hosted `Windows x64 ASan & Clang-Tidy`) | | |
| clang-tidy (`clang-cl-relwithdebinfo`, D15) | | |
| `tools/ci_linux_check.sh` | | |
| Staged development image: built from which commit | | |
| `[phase7a][hw]` | | |
| `[phase5][hw]` | | |
| `[phase6h][gpu][hw]` | | |

## Stories

Proof: CI is hosted CI, LVP is lavapipe under validation, HW is a hardware gate, OWN needs the owner.

| ID | Story | Issue | Depends on | Proof | Status | Commit | Evidence |
|---|---|---|---|---|---|---|---|
| S0.1 | Preflight and baseline |  |  | CI, HW | todo | | |
| S0.2 | Roadmap rows and tracker |  | S0.1 | review | todo | | |
| S0.3 | Required checks report on every pull request | #7 | S0.1 | CI | todo | | |
| S0.4 | Vulkan opt-in until the proof gate | #9, #14 | S0.1 | CI, HW | todo | | |
| S1.1 | ASG ABI v2: uid on create, abort of a failed create | #13 | W0 | CI | todo | | |
| S1.2 | Host principal and context quotas | #13 | S1.1 | CI | todo | | |
| S1.3 | Per-uid quotas for GL objects and Vulkan memory | #13 | S1.2 | CI | todo | | |
| S1.4 | ColorBuffer capability token on the host | #8 | S1.3 | CI | todo | | |
| S1.5 | Token in the gralloc handle and every guest open site | #8 | S1.4 | CI, HW | todo | | |
| S1.6 | Vulkan bind requires the token | #22 | S1.5 | CI | todo | | |
| S1.7 | Vulkan bind is deduplicated and budgeted | #25 | S1.6 | CI | todo | | |
| S1.8 | W1 gate: image rebuild, two-uid hardware tests | #8, #13, #22 | S1.1 to S1.7 | HW | todo | | |
| S2.1 | Status codes that must not poison a session | #24 | W1 | CI, LVP | todo | | |
| S2.2 | Zero host-visible memory | #23 | W1 | CI, LVP | todo | | |
| S2.3 | Last-use serials and the retire queue | #6 | W1 | CI, LVP | todo | | |
| S2.4 | Pool-owned objects in flight | #6 | S2.3 | CI | todo | | |
| S2.5 | Draw-time state and layout compatibility | #6 | W1 | CI, LVP | todo | | |
| S2.6 | Semaphore state and the shared-queue stall guard | #6 | S2.3 | CI, LVP | todo | | |
| S2.7 | The compositor never waits | #14 | W1 | CI, HW | todo | | |
| S2.8 | Honest Vulkan version, SKUs and driver identity | #9 | W1 | CI, HW | todo | | |
| S2.9 | Wire recorder, seed corpus and the validation oracle | #6, #7 | S2.3 to S2.6 | CI, LVP | todo | | |
| S2.10 | GPU process boundary design | #6 |  | review | todo | | |
| S2.11 | W2 gate | #6, #9, #14 | S2.1 to S2.10 | HW | todo | | |
| S3.1 | Audio node for the audio stack only | #12 | W1 | CI, HW | todo | | |
| S3.2 | Feature flags with evidence | #17 | W1 | CI, HW | todo | | |
| S3.3 | Kernel hardening and a verified tarball | #16 | W1 | CI, HW | todo | | |
| S3.4 | Hot-PC profile cache in the app's private directory | #19 | W1 | CI, HW | todo | | |
| S3.5a | Add user lunch target, boot, and audit ADB / root gates | #10 | S3.1 to S3.4 | HW | todo | | |
| S3.5b | Signing pipeline with throwaway keys and certificate scan | #10 | S3.5a | HW, OWN | todo | | |
| S3.6 | Identity policy | #11 | D9 decided | CI, OWN | todo | | |
| S3.7 | W3 gate: both image flavours | #10, #12, #16, #17 | S3.1 to S3.6 | HW | todo | | |
| S4.1 | NAT: host addresses and a table-driven egress policy | #18 | W0 | CI | todo | | |
| S4.2 | NAT: flow eviction and a connection budget | #18 | S4.1 | CI | todo | | |
| S4.3 | NAT: connected UDP and DNS reply matching | #18 | S4.1 | CI | todo | | |
| S4.4 | NAT: host resolver, test knob out of production | #18 | S4.3 | CI | todo | | |
| S4.5 | ADB: only authenticated sessions are protected | #20 | W0 | CI | todo | | |
| S4.6 | Workers that cannot terminate the VMM | #20 | W0 | CI | todo | | |
| S4.7 | ANGLE: bundled, pinned, loaded from the exe folder | #15 | W0 | CI | todo | | |
| S4.8 | W4 gate | #15, #18, #20 | S4.1 to S4.7 | HW | todo | | |
| S5.1 | Nightly fuzzing with a kept corpus and coverage | #7 | S2.9 | CI, OWN | todo | | |
| S5.2 | Nightly hardware gates as a commit status | #7 | W0 | OWN | todo | | |
| S5.3 | Pin Actions, tools and fetched sources by hash | #19 | W0 | CI | todo | | |
| S5.4 | Image manifest, package manifest, signing hook | #19, #10 | S3.5b, S4.7 | CI, OWN | todo | | |
| S5.5 | W5 gate | #7, #19 | S5.1 to S5.4 | CI | todo | | |
| S6.1 | dEQP-VK subset | #9 | W2, W3 | HW | todo | | |
| S6.2 | Three real Vulkan apps | #9 | W2, W3 | HW, OWN | todo | | |
| S6.3 | Fuzz budget met | #6 | S5.1 | CI | todo | | |
| S6.4 | Full gates on the final head, both flavours | all | W1 to W5 | HW, OWN | todo | | |
| S6.5 | Close-out | all | S6.1 to S6.4 | OWN | todo | | |

## Wave pull requests

| Wave | Branch | Pull request | Head commit | Gate result | Merged by the owner |
|---|---|---|---|---|---|
| W0 | `feat/phase-7a5-w0-setup` | | | | |
| W1 | `feat/phase-7a5-w1-ownership` | | | | |
| W2 | `feat/phase-7a5-w2-vulkan` | | | | |
| W3 | `feat/phase-7a5-w3-guest-image` | | | | |
| W4 | `feat/phase-7a5-w4-host-platform` | | | | |
| W5 | `feat/phase-7a5-w5-supply-chain` | | | | |
| W6 | `feat/phase-7a5-w6-proof` | | | | |

## Blockers and requests to the owner

| Date | Story | What is needed | Exact command or decision | Resolved |
|---|---|---|---|---|
| | | | | |

## Oracle findings (from S2.9)

No inputs and no reports here: the repository is public. One line per class of finding.

| Date | VUID or crash class | State: open, fixed, waiver proposed, waived | Regression file |
|---|---|---|---|
| | | | |

## Deviations from the plan

Where the source forced a different approach than the story describes. Decisions that change go in
`DECISIONS.md` as well.

| Date | Story | What the plan said | What was done and why |
|---|---|---|---|
| | | | |

## Log

- 2026-12-12: packet prepared against `cb568c0`. Nothing was built or run.
- 2026-12-13: pre-flight corrections and owner decisions (D2, D5, D6, D8, D9, D12, D14, D15) applied; S3.5 split into S3.5a and S3.5b; W2 splitting rule recorded (if S2.5, S2.6 or S2.9 gets too big for one review, split and log here without cutting scope).
