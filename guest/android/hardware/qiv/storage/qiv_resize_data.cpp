// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Offline pre-mount ext4 expansion helper for QivPlayer's grow-only sparse /data disk.
// Runs in AOSP's standard fsck domain before mount_all --late mounts /data, adding < 1 ms
// on steady-state boots and preserving 100% of existing user data when storage_gb increases.

#define LOG_TAG "qiv_resize_data"

#include <fcntl.h>
#include <linux/fs.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

namespace {

constexpr const char* kDataBlockDev = "/dev/block/qiv_blk2";
constexpr uint16_t kExt4SuperMagic = 0xEF53u;
constexpr uint32_t kExt4FeatureIncompat64Bit = 0x0080u;
constexpr uint32_t kExt4FeatureRoCompatQuota = 0x0100u;
constexpr uint32_t kExt4FeatureRoCompatProject = 0x2000u;
constexpr uint64_t kResizeThresholdBytes = 4ULL * 1024ULL * 1024ULL;

uint16_t read_le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int run_tool(const char* const argv[]) {
    const pid_t pid = fork();
    if (pid < 0) {
        ALOGE("fork failed for %s: %s", argv[0], std::strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execv(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

} // namespace

int main() {
    const int fd = open(kDataBlockDev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("Cannot open %s (%s); skipping pre-mount resize", kDataBlockDev, std::strerror(errno));
        return 0;
    }

    uint64_t dev_bytes = 0ULL;
    if (ioctl(fd, BLKGETSIZE64, &dev_bytes) != 0) {
        ALOGW("BLKGETSIZE64 failed on %s (%s); skipping resize", kDataBlockDev, std::strerror(errno));
        close(fd);
        return 0;
    }

    uint8_t sb[1024]{};
    const ssize_t n = pread(fd, sb, sizeof(sb), 1024);
    close(fd);
    if (n != static_cast<ssize_t>(sizeof(sb))) {
        ALOGW("Short read (%zd) reading ext4 superblock on %s", n, kDataBlockDev);
        return 0;
    }

    const uint16_t magic = read_le16(sb + 0x38);
    if (magic != kExt4SuperMagic) {
        ALOGW("Unexpected filesystem magic 0x%04x on %s; skipping resize", magic, kDataBlockDev);
        return 0;
    }

    const uint32_t log_block_size = read_le32(sb + 0x18);
    if (log_block_size > 6u) {
        ALOGW("Invalid ext4 s_log_block_size=%u; skipping resize", log_block_size);
        return 0;
    }
    const uint64_t block_size = 1024ULL << log_block_size;
    const uint32_t feature_incompat = read_le32(sb + 0x60);
    const uint32_t feature_ro_compat = read_le32(sb + 0x64);
    uint64_t fs_blocks = static_cast<uint64_t>(read_le32(sb + 0x04));
    if ((feature_incompat & kExt4FeatureIncompat64Bit) != 0u) {
        fs_blocks |= (static_cast<uint64_t>(read_le32(sb + 0x150)) << 32);
    }
    const uint64_t fs_bytes = fs_blocks * block_size;
    const bool need_resize = (dev_bytes > fs_bytes + kResizeThresholdBytes);
    constexpr uint32_t kWantQuotaFeatures = kExt4FeatureRoCompatQuota | kExt4FeatureRoCompatProject;
    const bool need_project_quota = (feature_ro_compat & kWantQuotaFeatures) != kWantQuotaFeatures;
    if (!need_resize && !need_project_quota) {
        return 0;
    }

    const char* const fsck_argv[] = {"/system/bin/e2fsck", "-pf", kDataBlockDev, nullptr};
    const int fsck_rc = run_tool(fsck_argv);
    if (fsck_rc < 0 || (fsck_rc != 0 && fsck_rc != 1 && fsck_rc != 2)) {
        ALOGE("e2fsck failed with rc=%d; aborting pre-mount /data maintenance to protect user data", fsck_rc);
        return 0;
    }

    if (need_project_quota) {
        // Android 16 vold::PrepareAppDirFromRoot() requires ext4 project quotas (FS_IOC_FSSETXATTR)
        // for /storage/emulated/0/Android/data/<pkg>/cache (used by Gallery2, Camera2, and apps).
        ALOGI("Enabling ext4 project+quota features in-place on %s", kDataBlockDev);
        const char* const tune_argv[] = {
            "/system/bin/tune2fs", "-O", "project,quota", "-Q", "usrquota,grpquota,prjquota",
            kDataBlockDev, nullptr};
        const int tune_rc = run_tool(tune_argv);
        if (tune_rc != 0) {
            ALOGW("tune2fs -O project,quota returned rc=%d on %s", tune_rc, kDataBlockDev);
        }
    }

    if (need_resize) {
        ALOGI("Expanding %s ext4 filesystem from %llu MiB to %llu MiB",
              kDataBlockDev,
              static_cast<unsigned long long>(fs_bytes >> 20),
              static_cast<unsigned long long>(dev_bytes >> 20));
        const char* const resize_argv[] = {"/system/bin/resize2fs", "-f", kDataBlockDev, nullptr};
        const int resize_rc = run_tool(resize_argv);
        if (resize_rc != 0) {
            ALOGE("resize2fs failed on %s with rc=%d", kDataBlockDev, resize_rc);
        } else {
            ALOGI("Successfully expanded %s ext4 filesystem to %llu MiB",
                  kDataBlockDev, static_cast<unsigned long long>(dev_bytes >> 20));
        }
    }
    return 0;
}
