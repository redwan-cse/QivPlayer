<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W3: Guest image

**Branch:** `feat/phase-7a5-w3-guest-image`. **Issues:** #10, #11, #12, #16, #17, part of #19.
**Touches guest:** yes.

Read section 8 of the design first. "The device directory" below is the directory that holds
`qivplayer_x86_64.mk`, `AndroidProducts.mk`, `ueventd.qivplayer.rc` and `sepolicy/`.

S3.1 to S3.4 are independent of each other. S3.5a and S3.5b come after them, because they build the
image they change. S3.5b and S3.6 have owner steps: do the part that needs no owner, then stop.

An image build takes hours. Batch the rebuilds: one after S3.1 to S3.4, one for each flavour in
S3.7. Do not rebuild after every story.

### S3.1 Audio node for the audio stack only (#12)

**Files:** Modify `ueventd.qivplayer.rc`, `sepolicy/qiv_hal.te`, `sepolicy/device.te` in the device
directory, the audio driver under `guest/kernel/drivers/qiv/` (its `miscdevice` mode),
`guest/tests/qiv_arm64_game_apk/jni/main.cpp` and its build file.
Test: `host/tests/test_phase7a5_hw.cpp`.

**Why:** `ueventd.qivplayer.rc` creates `/dev/qiv_audio` with mode 0666, and `qiv_hal.te` has
`allow appdomain qiv_audio_device:chr_file { open read write ioctl getattr };`. Any app can open the
raw audio device, bypass AudioFlinger's mixing and permission checks, and write to the ring the audio
HAL owns. The only caller that needs the rule is the test APK, whose `play_boot_tone_qiv_audio()`
opens the node directly.

**Do:**

- [ ] `grep -rn qiv_audio guest/` and list every opener. Expected: the audio HAL and the test APK.
      Anything else goes in the pull request description before you change a line.
- [ ] ueventd: `/dev/qiv_audio 0660 audioserver audio`. Use the user and group the audio HAL
      service really runs as: read its `.rc` file.
- [ ] Driver: if the `miscdevice` sets a mode, make it 0660, so the node is never wider than that
      before ueventd runs.
- [ ] Policy: delete the `appdomain` rule. Add a `neverallow` so it cannot come back. Remove
      `mlstrustedobject` from `qiv_audio_device`: only apps needed it.
- [ ] Test APK: replace the direct write with AAudio, so the tone goes through AudioFlinger like any
      app's audio.
- [ ] Hardware test: an app's `open("/dev/qiv_audio")` fails with `EACCES`, and the tone still
      reaches the host (the audio frame counter the existing gate reads keeps rising).

**Example (not compiled):**

```text
# ueventd.qivplayer.rc
/dev/qiv_audio            0660   audioserver audio

# sepolicy/qiv_hal.te: the appdomain rule is gone, and this keeps it gone
neverallow appdomain qiv_audio_device:chr_file { open read write ioctl };
```

```cpp
// guest/tests/qiv_arm64_game_apk/jni/main.cpp
#include <aaudio/AAudio.h>

static bool play_boot_tone_aaudio(int32_t sample_rate, int32_t frames) {
    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) {
        return false;
    }
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, sample_rate);
    AAudioStream* stream = nullptr;
    const aaudio_result_t opened = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (opened != AAUDIO_OK) {
        return false;
    }
    std::vector<int16_t> pcm(static_cast<size_t>(frames) * 2u);
    fill_sine(pcm, sample_rate);                       // the existing tone generator
    bool ok = AAudioStream_requestStart(stream) == AAUDIO_OK;
    ok = ok && AAudioStream_write(stream, pcm.data(), frames, 1000000000LL) == frames;
    (void)AAudioStream_requestStop(stream);
    (void)AAudioStream_close(stream);
    return ok;
}
```

**Verify:** the image builds, which proves the `neverallow` holds. On the device:
`qiv_host_tests.exe "[phase7a5][hw][audio]"`. The test causes one denial on purpose: count denials
before and after and expect exactly that one.

**Done when:** only the audio stack can open the node, and app audio still plays.

### S3.2 Feature flags with evidence (#17)

**Files:** Modify `qivplayer_x86_64.mk` and `qiv_unavailable_features.xml` in the device directory.
Create `feature_evidence.tsv` next to them, `tools/check_feature_evidence.py`, and
`guest/tests/golden/features_<sku>.txt`. Modify `tools/ci_linux_check.sh` (run the check) and
`host/tests/test_phase7a5_hw.cpp`.

**Why:** the makefile declares GPS, low-latency audio, `camera.full`, concurrent camera, flash and
autofocus, and the image has no hardware behind them. `qiv_unavailable_features.xml` lists only
Bluetooth, so the microphone is advertised with no capture path. Apps and the store filter on these
flags. A declared feature that does not work is a crash in someone's app.

**Do:**

- [ ] Write `feature_evidence.tsv`: one row per feature file the makefile copies, with four columns:
      the file name, the HAL or service that implements the feature, a command that shows it
      working, and the result of that command on the current image.
- [ ] Remove every copy that has no row. Expected to go: the GPS file, the low-latency audio file,
      the `camera.full`, concurrent, flash and autofocus files, and any dEQP level file. A camera
      feature stays only at the level the camera HAL reports.
- [ ] Add `android.hardware.microphone` to `qiv_unavailable_features.xml`. Item 5 of
      `FOLLOW-UPS.md` brings it back with a capture path.
- [ ] `tools/check_feature_evidence.py`: fail when the makefile copies a feature file that has no
      complete row. Run it from `ci_linux_check.sh`.
- [ ] Golden lists: `pm list features | sort` for each SKU, checked in. The hardware test compares
      the device's output with the golden list for the SKU it booted.
- [ ] The Vulkan files come from S2.8. This story only adds their evidence rows.

**Example (not compiled):**

```python
#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Fail when the device makefile declares a feature file that has no evidence row."""
import pathlib
import re
import sys

FEATURE_COPY = re.compile(r"frameworks/native/data/etc/([A-Za-z0-9_.\-]+\.xml)\s*:")


def declared(makefile_text: str) -> list[str]:
    return sorted(set(FEATURE_COPY.findall(makefile_text)))


def evidenced(tsv_text: str) -> set[str]:
    names = set()
    for number, line in enumerate(tsv_text.splitlines(), start=1):
        if not line.strip() or line.startswith("#"):
            continue
        cells = [cell.strip() for cell in line.split("\t")]
        if len(cells) != 4 or not all(cells):
            raise SystemExit(f"feature_evidence.tsv line {number}: need 4 non-empty columns")
        names.add(cells[0])
    return names


def main(makefile: str, evidence: str) -> int:
    have = evidenced(pathlib.Path(evidence).read_text(encoding="utf-8"))
    missing = [name for name in declared(pathlib.Path(makefile).read_text(encoding="utf-8"))
               if name not in have]
    for name in missing:
        print(f"no evidence for declared feature file: {name}", file=sys.stderr)
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
```

**Verify:** `python tools/check_feature_evidence.py <makefile> <tsv>` exits 0, and exits 1 when you
delete a row. On the device: `qiv_host_tests.exe "[phase7a5][hw][features]"`.

**Done when:** every declared feature has a row, CI enforces it, and the device's list equals the
golden list.

### S3.3 Kernel hardening and a verified tarball (#16)

**Decision:** D10.

**Files:** Create `guest/kernel/configs/linux-6.1-qiv-hardening.fragment` and
`guest/kernel/configs/linux-6.1-qiv-shipping.fragment` (start from
`docs/plans/phase-7a5/snippets/hardening.fragment`). Modify
`guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`, `guest/kernel/scripts/build_kernel.sh`,
`tools/ci_linux_check.sh`. Test: a shell test for the tarball check, `host/tests/test_phase7a5_hw.cpp`.

**Why:** the kernel is built from `allnoconfig` plus a fragment that sets `CONFIG_RANDOMIZE_BASE=n`
and leaves out the usual hardening. `build_kernel.sh` downloads the 6.1.193 tarball from
cdn.kernel.org and builds it without checking a hash. The guest kernel is what separates apps from
each other and from the paravirtual devices, and after W1 it is also the party that vouches for
each app's uid.

**Do:**

- [ ] Tarball: pin the SHA-256 in `build_kernel.sh` and check it before unpacking. Take the value
      from kernel.org's signed `sha256sums.asc` for that release directory, after verifying the
      signature the way kernel.org's signature page describes. Record the key fingerprint you used
      in the commit message. Never type a hash from memory, and never copy the hash of the file you
      just downloaded.
- [ ] Shell test: a copy of the tarball with one byte appended must make the script fail before it
      unpacks anything.
- [ ] Hardening fragment for both flavours: KASLR, stack protector, hardened usercopy, FORTIFY,
      slab freelist hardening, zero-initialised allocations and stack, strict kernel memory
      permissions, no `/dev/mem`, no kexec, restricted dmesg, unprivileged BPF off.
- [ ] Shipping fragment: `DEBUG_FS`, `USER_NS` and `SECURITY_SELINUX_DEVELOP` off. `IKCONFIG_PROC`
      stays on.
- [ ] Before you turn any option off, look it up in `kernel/configs/` of the AOSP tree (the base
      and conditional requirements for 6.1). If Android requires it on, keep it on and log the
      deviation in `DECISIONS.md`.
- [ ] `MODULES` is on only because the BPF JIT needs the module allocator. No module is shipped.
      Add `MODULE_SIG_FORCE` so that nothing can be loaded, and check that the build container has
      what the build-time signing key needs.
- [ ] Extend `REQUIRED_Y` and `REQUIRED_DISABLED` in `build_kernel.sh` with the new options, so a
      silently dropped option fails the build. `make olddefconfig` drops options whose dependencies
      are missing without saying so.
- [ ] KASLR needs a loader that lets the kernel relocate. Find how the VMM loads the kernel. If it
      enters the compressed image through the Linux boot protocol, show that `_text` differs between
      two boots on the development image. If it loads an uncompressed image at a fixed address,
      KASLR cannot take effect: keep the option, state the limit in the pull request, and point item
      10 of `FOLLOW-UPS.md` at it.
- [ ] Measure boot time and idle CPU before and after. The project limits still apply.

**Example (not compiled):**

```bash
# guest/kernel/scripts/build_kernel.sh
KERNEL_VERSION="6.1.193"
# From kernel.org's signed sha256sums.asc. Change it together with KERNEL_VERSION.
KERNEL_TARBALL_SHA256="REPLACE_WITH_THE_VALUE_FROM_THE_SIGNED_LIST"

verify_tarball() {
    local file="$1"
    if [[ ! "${KERNEL_TARBALL_SHA256}" =~ ^[0-9a-f]{64}$ ]]; then
        echo "KERNEL_TARBALL_SHA256 is not a SHA-256" >&2
        return 1
    fi
    if ! echo "${KERNEL_TARBALL_SHA256}  ${file}" | sha256sum --check --strict --status; then
        echo "kernel tarball hash mismatch: ${file}" >&2
        return 1
    fi
}

REQUIRED_Y+=(
    CONFIG_RANDOMIZE_BASE CONFIG_STACKPROTECTOR_STRONG CONFIG_HARDENED_USERCOPY
    CONFIG_FORTIFY_SOURCE CONFIG_SLAB_FREELIST_HARDENED CONFIG_INIT_ON_ALLOC_DEFAULT_ON
    CONFIG_STRICT_KERNEL_RWX CONFIG_IKCONFIG_PROC
)
if [[ "${QIV_KERNEL_FLAVOUR:-dev}" == "shipping" ]]; then
    REQUIRED_DISABLED+=(CONFIG_DEBUG_FS CONFIG_USER_NS CONFIG_SECURITY_SELINUX_DEVELOP)
fi
```

**Verify:** `bash guest/kernel/scripts/build_kernel.sh "$PWD/build/guest"` for both flavours, then
`grep -E 'RANDOMIZE_BASE|STACKPROTECTOR_STRONG|HARDENED_USERCOPY|DEBUG_FS|USER_NS' build/guest/kernel.config`.
The tampered-tarball test fails as expected. The boot gate `[phase5][hw]` passes on the new kernel.

**Done when:** the final `.config` shows the options for each flavour, a wrong tarball stops the
build, and the KASLR result is stated either way.

### S3.4 Hot-PC profile cache in the app's private directory (#19)

**Files:** Modify `guest/android/patches/digitalis/qiv_pcache.hpp`,
`guest/android/patches/digitalis/apply_digitalis_patches.sh`,
`guest/android/patches/digitalis/README.md`, `init.qivplayer.system_ext.rc`, `sepolicy/file_contexts`
(the label for `/data/misc/berberis`), and any SELinux policy rule written for the shared directory.
Test: `guest/tests/linux_vk_pcache_test.cpp`, `host/tests/test_android_hal_logic.cpp`,
`host/tests/test_phase5_gaming_stack.cpp`, `host/tests/test_phase7a_hw.cpp`,
`host/tests/test_phase7a5_hw.cpp`.

**Why:** `init.qivplayer.system_ext.rc` runs `mkdir /data/misc/berberis 1777 system system`. Every
app can write there. The pcache stores a hot-PC profile (guest code offsets for Gear-2 promotion,
not translated x86_64 code), so the real risks are squatting on another app's file name, metadata
leaks and unbounded writes in a world-writable directory, not direct code execution.

**Do:**

- [ ] Find how the cache directory is chosen and how a cached profile is loaded and checked. Write
      both in the pull request description.
- [ ] Failing test first: opening a cache under a directory that is group or world writable, or
      that another uid owns, must be refused.
- [ ] Capture the app's private directory from the native bridge `initialize()` call and use it in
      the `LoadGuestLibrary()` hook (`apply_digitalis_patches.sh`). Put the cache in a
      `berberis_pcache` subdirectory, created `0700`.
- [ ] Before use, `lstat` the directory: a real directory, owned by the calling uid, no group or
      world bits. Open cache files with `O_NOFOLLOW`.
- [ ] Validate every loaded offset against the loaded guest library's executable range (reject
      out-of-range offsets before feeding them to Gear-2 promotion).
- [ ] Remove the `mkdir` line, the `/data/misc/berberis` `file_contexts` label, and every policy
      rule that existed only for the shared directory. Update `guest/android/patches/digitalis/README.md`
      and all tests referencing `/data/misc/berberis` (`test_phase7a_hw.cpp`,
      `test_phase5_gaming_stack.cpp`, `test_android_hal_logic.cpp`, `linux_vk_pcache_test.cpp`). No
      release has shipped, so no migration is needed. Say that in the commit.
- [ ] Hardware tests that clear or corrupt the cache through `adb shell` must access the private
      directory via `run-as` on the test APK so they also work on the `user` image.

**Example (not compiled):**

```cpp
// A cache directory is usable only when this app owns it and nobody else can write to it.
[[nodiscard]] inline bool pcache_dir_is_private(const char* path) noexcept {
    struct stat st {};
    if (::lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;                                    // missing, or a symlink
    }
    return st.st_uid == ::geteuid() && (st.st_mode & (S_IRWXG | S_IRWXO)) == 0;
}

[[nodiscard]] inline bool pcache_prepare(const std::string& private_dir, std::string& out_dir) {
    if (private_dir.empty()) {
        return false;                                    // no cache is better than a shared one
    }
    out_dir = private_dir + "/berberis_pcache";
    if (::mkdir(out_dir.c_str(), 0700) != 0 && errno != EEXIST) {
        return false;
    }
    return pcache_dir_is_private(out_dir.c_str());
}
```

**Verify:** `bash tools/ci_linux_check.sh` (it builds and runs the cache test). On the device:
`adb shell ls -ld /data/misc/berberis` reports that the directory does not exist, an ARM64 test app
starts twice, and the second start reports cache hits.

**Done when:** no hot-PC profile cache is reachable by another uid, and the `run-as` cache tests
work on both `userdebug` and `user` images.

### S3.5a Add user lunch target, boot, and audit ADB / root gates (#10)

**Files:** Modify `AndroidProducts.mk` and `qivplayer_x86_64.mk` in the device directory,
`guest/android/patches/init/apply_init_patch.sh`, `host/tests/test_phase6f_hw.cpp` and any other
test that asserts the build type.

**Why:** the image is a `userdebug` build signed with the AOSP test keys, whose private halves are
public. `apply_init_patch.sh` then rewrites `userdebug` to `user` and `test-keys` to `release-keys`,
and `test_phase6f_hw.cpp` asserts `ro.build.type == "user"`. The test APKs are in
`PRODUCT_PACKAGES`, so they would ship. Before building the signing pipeline, we must prove that a
real `user` target builds, boots, works with the injected `/qiv_host_adb_key`, and exposes every
gate command that needs root. No signing work lands in this story.

**Do:**

- [ ] Add `qivplayer_x86_64-bp4a-user` to the lunch choices.
- [ ] Move `QivTestApk`, `QivVkTestApk` and every other test package to `PRODUCT_PACKAGES_DEBUG`.
- [ ] Remove the build-type and build-tag rewrite from `apply_init_patch.sh`. Keep the rest of the
      patch.
- [ ] Tests assert the truth for the flavour they run on. A test that needs root reports "not run:
      needs root" on the `user` image. It does not pass silently.
- [ ] Build and boot `qivplayer_x86_64-bp4a-user` (unsigned/test-keyed build for this story only;
      no signing work before this succeeds).
- [ ] Report in the PR whether `adbd` works with the injected `/qiv_host_adb_key` on the `user`
      image, and list every host ADB operation and every hardware gate command that needs root.
      Each item needs a path that works on the `user` image, or it is a blocker—stop for the owner
      if anything has no path.
- [ ] Report in the PR whether `OVERRIDE_TARGET_FLATTEN_APEX` still has any effect on AOSP 16, and
      whether `tools/build_aosp16.sh` repacks to EROFS or only copies `system.img`.

**Verify:** the `user` target builds and boots; `getprop ro.build.type` is `user`,
`pm list packages | grep -i qivtest` is empty, and `adbd` + root-gate audit results are recorded in
the PR and `PROGRESS.md`.

**Done when:** the `user` target builds and boots, `adbd` with `/qiv_host_adb_key` is verified, the
root-gate audit and PR answers (`OVERRIDE_TARGET_FLATTEN_APEX`, `build_aosp16.sh` copy vs EROFS
repack) are recorded, and any blocker is escalated.

### S3.5b Signing pipeline with throwaway keys and certificate scan (#10)

**Decision:** D8 (decided). The owner generates and keeps the release keys outside the repository
and CI. Complete the "without the owner" section with throwaway keys, then stop at the Owner
section. You never read, copy or print owner key material.

**Files:** Modify `tools/build_aosp16.sh`. Create `tools/scan_image_certs.py`.

**Do, without the owner:**

- [ ] `build_aosp16.sh` gets a shipping mode: lunch `qivplayer_x86_64-bp4a-user`, `m dist`, then
      `sign_target_files_apks` with the keys in `QIV_RELEASE_KEYS_DIR`, then
      `img_from_target_files`. The script refuses to run in shipping mode when the variable is unset
      or points inside the repository.
- [ ] Every entry of `META/apkcerts.txt` and `META/apexkeys.txt` in the target files must map to an
      owner key. APEX payload keys are separate from APK keys: list them and pass each one. If the
      board enables verified boot, replace its keys in the same step. If it does not, say so in the
      image manifest (S5.4).
- [ ] `tools/scan_image_certs.py`: compute the fingerprints of every certificate under
      `build/make/target/product/security` and of every test key that ships with an APEX in the
      tree, then fail if any APK or APEX in the signed image carries one of them. Compute the
      fingerprints from the tree. Do not hard-code them.
- [ ] Dry run: generate throwaway keys in a temporary directory outside the repository, run the
      whole pipeline, run the certificate scan, and label the output `DRYRUN`. This proves the
      pipeline. It is not a release.

**Owner:**

- [ ] Generate the release keys with the AOSP key tool, store them outside the repository and
      outside CI, and set `QIV_RELEASE_KEYS_DIR`.
- [ ] Run the shipping build, or authorise the agent to run it for one named commit.

**Example (not compiled):**

```bash
# tools/build_aosp16.sh, shipping mode (shape only: read the tool's --help in the tree)
if [[ "${QIV_IMAGE_FLAVOUR:-dev}" == "shipping" ]]; then
    : "${QIV_RELEASE_KEYS_DIR:?set QIV_RELEASE_KEYS_DIR to the release key directory}"
    case "$(realpath "${QIV_RELEASE_KEYS_DIR}")" in
        "$(realpath "${REPO_ROOT}")"/*) echo "release keys must not live in the repository" >&2; exit 1 ;;
    esac
    lunch qivplayer_x86_64-bp4a-user
    m dist
    target_files="$(ls "${DIST_DIR}"/*-target_files*.zip)"
    sign_target_files_apks -o -d "${QIV_RELEASE_KEYS_DIR}" \
        "${apex_key_args[@]}" "${target_files}" "${DIST_DIR}/signed-target_files.zip"
    img_from_target_files "${DIST_DIR}/signed-target_files.zip" "${DIST_DIR}/signed-img.zip"
    python3 tools/scan_image_certs.py --tree "${AOSP_ROOT}" --image-zip "${DIST_DIR}/signed-img.zip"
fi
```

```python
# tools/scan_image_certs.py (core idea)
def fingerprints_of_test_certs(tree: pathlib.Path) -> set[str]:
    found = set()
    for pem in tree.glob("build/make/target/product/security/*.x509.pem"):
        out = subprocess.run(["openssl", "x509", "-in", str(pem), "-noout", "-fingerprint", "-sha256"],
                             check=True, capture_output=True, text=True).stdout
        found.add(out.split("=", 1)[1].strip().replace(":", "").lower())
    return found            # add the APEX test keys in the tree the same way


def signer_fingerprints(apk: pathlib.Path) -> set[str]:
    out = subprocess.run(["apksigner", "verify", "--print-certs", str(apk)],
                         check=True, capture_output=True, text=True).stdout
    return {line.rsplit(":", 1)[1].strip().lower()
            for line in out.splitlines() if "certificate SHA-256 digest" in line}
```

**Verify:** the dry run ends with a signed image and a clean scan. Run the scan on the development
image too: it must fail there, which proves the scan can see test keys. On the user image:
`getprop ro.build.type` is `user`, `getprop ro.build.tags` is `release-keys`,
`pm list packages | grep -i qivtest` is empty.

**Done when:** the pipeline is proven with throwaway keys, the scan works in both directions, the
ADB list is in the pull request, and the owner steps are handed over with exact commands.

### S3.6 Identity policy (#11)

> **Phase 6I note (2026-12-13).** The owner decided D17: a new instance is a Galaxy S23 Ultra
> with Adreno (TM) 740, and the neutral identity is no longer offered. The list "Do, under
> the plan's default" below is superseded. S3.6 still owes: the single policy switch with its
> test, the template `docs/legal/identity-and-play-flow.md` with the owner's record and the
> notice text, and the rule that nothing downloads or installs Play components without an
> explicit user action. The example test "a new instance gets the neutral identity" no
> longer applies: the default is tested in `host/tests/test_phase6i_unit.cpp`.

**Decision:** D9. This is a legal question and the owner's. Stop here if D9 is not decided. Do not
write legal conclusions.

**Files:** Modify `host/app/device_presets.cpp`, `host/app/gms_installer.cpp` and the UI that offers
them. Create `docs/legal/identity-and-play-flow.md` as a template for the owner.
Test: `host/tests/` (the existing preset tests).

**Why:** the host ships 13 real device identities and a flow that installs the Play Store. Whether
QivPlayer may present itself as those devices, and under which terms the Play flow may be offered,
is not something code review can answer.

**Do, before the decision (the same under every outcome):**

- [ ] Put the policy behind one switch with a test, so the decision becomes a one-line change.
- [ ] Write the template with the questions the owner has to answer: use of manufacturer and model
      names, what the build fingerprint claims, the terms that apply to the Play flow on an
      uncertified device, and what the user is told.

**Do, under the plan's default (neutral by default, presets and Play flow opt-in):**

- [ ] The default identity names QivPlayer and nothing else. S2.8 already made the Vulkan identity
      neutral.
- [ ] Presets are reachable only through an explicit choice, behind a notice whose text the owner
      supplies.
- [ ] Nothing downloads or installs the Play components without an explicit user action.
- [ ] If the owner decides otherwise, implement that decision and record it in `DECISIONS.md`.

**Example (not compiled):**

```cpp
enum class IdentityPolicy : uint8_t {
    NeutralOnly,       // presets are not offered at all
    PresetsOptIn,      // the plan's default: neutral unless the user chooses a preset
};

inline constexpr IdentityPolicy kIdentityPolicy = IdentityPolicy::PresetsOptIn;

TEST_CASE("a new instance gets the neutral identity", "[app][identity][f6]") {
    const DevicePreset& preset = default_device_preset();
    REQUIRE(preset.is_neutral);
    REQUIRE(std::string_view(preset.manufacturer) == "QivPlayer");
}
```

**Verify:** `qiv_host_tests.exe "[app][identity]"`. A new instance boots with the neutral identity:
check `getprop ro.product.manufacturer` and `ro.product.model`.

**Done when:** the owner's record exists, and the code does what the record says.

### S3.7 W3 gate: both image flavours (#10, #12, #16, #17)

**Do:**

- [ ] Build the development image and kernel from the wave head. Record the hashes.
- [ ] Run the full D16 non-soak hardware suite from the master plan plus `[phase7a5][hw][audio]`
      and `[phase7a5][hw][features]` on the development image.
- [ ] Build the dry-run user image with the shipping kernel. Run every gate that needs no root on
      it. For each gate that cannot run, say why.
- [ ] On the user image: `ro.build.type`, `ro.build.tags`, no test package, a clean certificate
      scan, `ls -ld /data/misc/berberis` fails, and an app cannot open `/dev/qiv_audio`.
- [ ] SELinux is enforcing on both, with 0 QivPlayer denials apart from the ones the negative tests
      cause on purpose.
- [ ] If the ADB list of S3.5a has an open item, the user image cannot pass. Report that. Do not
      work around it.

**Verify (D16 wave gate):** run the single D16 hardware gate command block in
`docs/plans/2026-12-12-phase-7a5-hardening.md` with `$IncludeSoak = $false` and
`$WaveFilters = @('[phase7a5][hw][audio]', '[phase7a5][hw][features]')` (every `[hw]` test except
`[soak]`, all 9 non-soak switches set, per-filter JUnit validation, optional-GMS skip allow-list
only).

**Done when:** the wave gate in the master plan passes on the development image, the user image
results are listed gate by gate, and you have stopped for the owner.
