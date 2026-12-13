<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 decisions

Status values: `default` (the plan's choice, the owner may change it), `owner` (the agent stops until
the owner fills in the Decided column), `decided` (the owner confirmed it).

| ID | Question | Plan's choice | Why | Status | Decided |
|---|---|---|---|---|---|
| D1 | Branch and PR model | One branch and one draft PR per wave. Merge commits. The agent never merges | Small reviews, and security fixes do not wait for unrelated work | default | |
| D2 | Is Vulkan the default renderer? | No. ANGLE is the default, Vulkan is opt-in until S6.1 to S6.4 pass | #14 blocks the default, and there is no conformance or real-app proof yet | default | |
| D3 | What identifies an app to the host? | uid and tgid reported by the guest kernel on context create. Quotas per uid | The driver already reports tgid. The kernel is the only party that can vouch for a process | default | |
| D4 | How is ColorBuffer access controlled? | A 128-bit host token in the gralloc handle | It follows the buffer through binder with no extra calls | default | |
| D5 | Which Vulkan version is reported? | The highest fully backed, capped at 1.2 while apps share one host device | 1.3 requires `bufferDeviceAddress`, which is a cross-app read on a shared device | default | |
| D6 | Which `VkDriverId`? | Keep the current non-preset value. Do not report a hardware vendor's ID by default | A registered QivPlayer ID needs a request to Khronos, which is the owner's call | owner | |
| D7 | Where do nightly hardware gates run? | A scheduled task on the workstation that posts a commit status | A self-hosted runner on a public repository can be handed a pull request's code | default | |
| D8 | What is shipped? | A `user` build signed with the owner's keys through `sign_target_files_apks` | The test keys are public, and the build-tag rewrite is untrue | owner | |
| D9 | Device identities and the Play Store flow | Neutral identity by default. Presets and the Play flow are opt-in | The question is legal, not technical. This default is the reversible one | owner | |
| D10 | Kernel debug options | KASLR on. `DEBUG_FS`, `USER_NS`, `SELINUX_DEVELOP` off in the shipping kernel. `IKCONFIG_PROC` stays | Android expects `/proc/config.gz`. The others are not needed by a shipping image | default | |
| D11 | DNS and IPv6 | The host's resolver first, 1.1.1.1 as fallback. IPv6 is deferred | Works behind VPNs and corporate DNS | default | |
| D12 | Code signing of the exe | Packages say "unsigned" until a certificate exists | Needs a purchase | owner | |
| D13 | GPU process | Design document in 7A.5, build later | It is a phase of its own | default | |
| D14 | Where do nightly fuzz findings go? | Encrypted to the owner's `age` key. Never a public log or artifact | The repository is public, and a crashing input is a working exploit for a bug that is not fixed yet | owner | |

## Log

Add a dated line whenever a decision changes or the source forces a deviation from the plan.

- 2026-12-12: packet prepared against `cb568c0`.
- 2026-12-12: D14 added while writing W5. The owner step is to generate the key pair and commit the
  public recipient as `.github/fuzz-artifact-recipient.txt`.
