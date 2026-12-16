// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Portable Linux ASan + UBSan verification harness for Vulkan 1.3 wire codecs
// (bounded reader/writer + malformed packet fuzzing) and Digitalis qiv_pcache.

#if __has_include(<vulkan/vulkan.h>)
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#endif

#include <qiv/gfx/vk_wire_codec.hpp>
#include "patches/digitalis/qiv_pcache.hpp"
#include "vk_qiv_opcodes.h"
#include "vk_qiv_pod_codecs.hpp"
#include "vk_qiv_wire.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <span>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

uint32_t xorshift32(uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

void test_vk_wire_codec_roundtrip_and_bounds() {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;

    QivVkHostCapsPayload caps{};
    caps.api_version = (1u << 22) | (3u << 12);
    caps.vendor_id = 0x1002u;
    caps.device_id = 0x744Cu;
    caps.feature_bits = qiv::gfx::kVkFeatMultiDrawIndirect | qiv::gfx::kVkFeatSamplerAnisotropy;
    caps.vk12_feature_bits = qiv::gfx::kVk12FeatTimelineSemaphore;
    caps.vk13_feature_bits = qiv::gfx::kVk13FeatDynamicRendering | qiv::gfx::kVk13FeatSynchronization2;
    caps.ext_bits = qiv::gfx::kVkExtDynamicRendering | qiv::gfx::kVkExtSynchronization2;
    caps.device_local_heap_bytes = 4ULL << 30;
    caps.host_visible_heap_bytes = 2ULL << 30;

    QivVkPodCmdSetCullMode cull{};
    cull.cullMode = 2u;
    QivVkPodCmdBindIndexBuffer idx{};
    idx.buffer = 0xAABBCCDDEEFF0011ULL;
    idx.offset = 512ULL;
    idx.indexType = 1u;

    const std::array<uint8_t, 7> payload = {1u, 3u, 5u, 7u, 9u, 11u, 13u};
    const std::array<uint64_t, 4> handles = {10ULL, 20ULL, 30ULL, 40ULL};

    VkWireWriter w;
    assert(w.write_pod(caps));
    assert(w.write_pod(cull));
    assert(w.write_pod(idx));
    assert(w.write_bytes(payload));
    assert(w.write_array<uint64_t>(handles));
    const std::vector<uint8_t> pkt = w.finish_packet(QIV_VK_OP_QIV_CMD_BUFFER_BLOB, 1234ULL);
    assert(pkt.size() >= sizeof(QivVkPacketHeader));

    QivVkPacketHeader hdr{};
    auto r = VkWireReader::open_packet(pkt, hdr);
    assert(r.has_value());
    assert(hdr.opcode == QIV_VK_OP_QIV_CMD_BUFFER_BLOB);
    assert(hdr.sync_id == 1234ULL);

    QivVkHostCapsPayload caps_out{};
    QivVkPodCmdSetCullMode cull_out{};
    QivVkPodCmdBindIndexBuffer idx_out{};
    std::span<const uint8_t> bytes_out;
    assert(r->read_pod(caps_out));
    assert(r->read_pod(cull_out));
    assert(r->read_pod(idx_out));
    assert(r->read_bytes(bytes_out));
    auto handles_out = r->read_array<uint64_t>(16u);
    assert(handles_out.has_value());
    assert(r->at_end());
    assert(std::memcmp(&caps, &caps_out, sizeof(caps)) == 0);
    assert(cull_out.cullMode == 2u);
    assert(idx_out.buffer == 0xAABBCCDDEEFF0011ULL);
    assert(bytes_out.size() == payload.size());
    assert((*handles_out)[3] == 40ULL);

    // Overflow & max_count bounds
    {
        VkWireWriter ovf;
        const uint64_t huge_count = (std::numeric_limits<uint64_t>::max() / sizeof(uint64_t)) + 1ULL;
        assert(ovf.write_pod<uint64_t>(huge_count));
        const auto ovf_pkt = ovf.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 5ULL);
        QivVkPacketHeader oh{};
        auto ordr = VkWireReader::open_packet(ovf_pkt, oh);
        assert(ordr.has_value());
        assert(!ordr->read_array<uint64_t>(std::numeric_limits<size_t>::max()).has_value());
    }
    {
        VkWireWriter cap_w;
        assert(cap_w.write_pod<uint64_t>(32ULL));
        const auto cap_pkt = cap_w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, 6ULL);
        QivVkPacketHeader ch{};
        auto cr = VkWireReader::open_packet(cap_pkt, ch);
        assert(cr.has_value());
        assert(!cr->read_array<uint32_t>(4u).has_value());
    }

    // Opcode bounds & protocol handshake hash
    static_assert(QIV_VK_WIRE_PROTOCOL_VERSION == 4u);
    static_assert(QIV_VK_OPCODE_TABLE_HASH != 0ULL);
    static_assert(sizeof(QivVkHandshakeRequest) == 16u);
    static_assert(sizeof(QivVkHostCapsPayload) == 592u);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_QUERY_HOST_CAPS) != 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE) != 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_BASE - 1u) == 0);
    assert(qiv_vk_opcode_is_valid(QIV_VK_OP_EXT_LAST + 1u) == 0);

    // Malformed wire packet fuzzing under ASan + UBSan
    uint32_t rng = 0x51A7BEEFu;
    std::vector<uint8_t> fuzz_buf;
    for (uint32_t iter = 0u; iter < 1000u; ++iter) {
        const size_t len = xorshift32(rng) % 256u;
        fuzz_buf.resize(len);
        for (size_t i = 0u; i < len; ++i) {
            fuzz_buf[i] = static_cast<uint8_t>(xorshift32(rng) & 0xFFu);
        }
        QivVkPacketHeader fh{};
        if (auto fr = VkWireReader::open_packet(fuzz_buf, fh)) {
            QivVkPodCmdDraw d{};
            (void)fr->read_pod(d);
            std::span<const uint8_t> s;
            (void)fr->read_bytes(s, 4096u);
            (void)fr->read_array<uint32_t>(64u);
        }
        QivVkReplyHeader rh{};
        if (auto rr = VkWireReader::open_reply(fuzz_buf, rh)) {
            uint64_t val = 0ULL;
            (void)rr->read_pod(val);
            (void)rr->read_array<uint64_t>(64u);
        }
    }
}

void test_pcache_v2_hot_registry_asan() {
    using qiv::pcache::HotPcRegistry;
    using qiv::pcache::PcacheEntry;
    using qiv::pcache::PcacheLoadStatus;
    using qiv::pcache::QivPcacheHeader;

    static_assert(qiv::pcache::kPcacheVersion == 2u);
    static_assert(qiv::pcache::kMaxPcacheEntriesPerLib == 4096u);
    static_assert(qiv::pcache::kPcacheFlagHotGear2 == 1u);

    const uint64_t fp = qiv::pcache::compute_library_fingerprint("/data/app/libgame.so", 4096ULL, 12345ULL);
    assert(fp != 0ULL);
    const std::vector<PcacheEntry> entries = {
        {0x1000ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
        {0x2400ULL, 32u, qiv::pcache::kPcacheFlagHotGear2},
    };
    const auto blob = qiv::pcache::serialize_pcache(fp, entries);
    std::vector<PcacheEntry> loaded;
    assert(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp, loaded) == PcacheLoadStatus::Hit);
    assert(loaded.size() == 2u);
    assert(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp ^ 1ULL, loaded) == PcacheLoadStatus::Miss);

    // Stale v1 header -> Corrupt
    auto stale_v1 = blob;
    QivPcacheHeader hdr{};
    std::memcpy(&hdr, stale_v1.data(), sizeof(hdr));
    hdr.version = 1u;
    std::memcpy(stale_v1.data(), &hdr, sizeof(hdr));
    assert(qiv::pcache::validate_and_load_pcache(stale_v1.data(), stale_v1.size(), fp, loaded) ==
           PcacheLoadStatus::Corrupt);

    // Bitflipped v2 payload -> Corrupt
    auto corrupt = blob;
    corrupt.back() ^= 0x5Au;
    assert(qiv::pcache::validate_and_load_pcache(corrupt.data(), corrupt.size(), fp, loaded) ==
           PcacheLoadStatus::Corrupt);

    // ASLR relocation round-trip: record at 0x7000'0000, reload at 0x7F00'0000.
    constexpr uint64_t kColdBase = 0x7000'0000ULL;
    constexpr uint64_t kWarmBase = 0x7F00'0000ULL;
    constexpr uint64_t kLibSpan = 0x0010'0000ULL;
    HotPcRegistry cold_reg;
    cold_reg.register_library("/data/app/libgame.so", kColdBase, kColdBase + kLibSpan, fp, {});
    assert(cold_reg.record_hot_pc(kColdBase + 0x1000ULL));
    assert(!cold_reg.record_hot_pc(kColdBase + 0x1000ULL)); // Dedup
    assert(cold_reg.record_hot_pc(kColdBase + 0x2400ULL));
    assert(!cold_reg.record_hot_pc(kColdBase + kLibSpan)); // OOB
    const auto cold_entries = cold_reg.export_entries("/data/app/libgame.so");
    assert(cold_entries.size() == 2u);
    const auto v2_blob = qiv::pcache::serialize_pcache(fp, cold_entries);
    std::vector<PcacheEntry> warm_entries;
    assert(qiv::pcache::validate_and_load_pcache(v2_blob.data(), v2_blob.size(), fp, warm_entries) ==
           PcacheLoadStatus::Hit);

    HotPcRegistry warm_reg;
    warm_reg.register_library("/data/app/libgame.so", kWarmBase, kWarmBase + kLibSpan, fp, warm_entries);
    assert(warm_reg.warm_promotion_count() == 0ULL);
    assert(warm_reg.is_known_hot_pc(kWarmBase + 0x1000ULL));
    assert(warm_reg.is_known_hot_pc(kWarmBase + 0x2400ULL));
    assert(!warm_reg.is_known_hot_pc(kWarmBase + 0x1004ULL));
    assert(!warm_reg.is_known_hot_pc(kColdBase + 0x1000ULL));
    assert(warm_reg.warm_promotion_count() == 2ULL);

    // Clamping > 4096 unique PCs + periodic flush every 64 new entries under ASan/UBSan.
    constexpr uint64_t kClampBase = 0x7100'0000ULL;
    constexpr uint64_t kClampSpan = 0x0100'0000ULL;
    HotPcRegistry clamp_reg;
    clamp_reg.register_library("/data/app/libclamp.so", kClampBase, kClampBase + kClampSpan, fp ^ 7ULL, {});
    size_t flushes = 0u;
    std::vector<PcacheEntry> snap;
    for (uint64_t i = 0u; i < 4500u; ++i) {
        const bool ok = clamp_reg.record_hot_pc(kClampBase + i * 4ULL, &snap);
        if (i < qiv::pcache::kMaxPcacheEntriesPerLib) {
            assert(ok);
            if (((i + 1u) % 64u) == 0u) {
                ++flushes;
                assert(snap.size() == i + 1u);
            } else {
                assert(snap.empty());
            }
        } else {
            assert(!ok);
            assert(snap.empty());
        }
    }
    assert(flushes == qiv::pcache::kMaxPcacheEntriesPerLib / 64u);
    assert(clamp_reg.export_entries("/data/app/libclamp.so").size() == qiv::pcache::kMaxPcacheEntriesPerLib);

    // One-time warm promotion log latch + early milestones {1, 8, 32} + 64-stride + coordinator ordering.
    assert(warm_reg.try_claim_warm_promotion_log());
    assert(!warm_reg.try_claim_warm_promotion_log());
    {
        HotPcRegistry early_reg;
        constexpr uint64_t kEarlyBase = 0x7200'0000ULL;
        early_reg.register_library(
            "/data/app/libearly.so", kEarlyBase, kEarlyBase + 0x10'0000ULL,
            fp ^ 9ULL, {}, "/data/user/0/com.qivplayer.test/berberis_pcache/u1000_early.pcache");
        std::vector<size_t> counts;
        qiv::pcache::PcacheFlushBatch b{};
        qiv::pcache::PcacheFlushBatch saved_first{};
        qiv::pcache::PcacheFlushBatch saved_second{};
        for (uint64_t i = 0u; i < 100u; ++i) {
            assert(early_reg.record_hot_pc_for_flush(kEarlyBase + i * 4ULL, &b));
            if (!b.entries.empty()) {
                counts.push_back(b.entries.size());
                if (counts.size() == 1u) {
                    saved_first = b;
                } else if (counts.size() == 2u) {
                    saved_second = b;
                }
            }
        }
        assert((counts == std::vector<size_t>{1u, 8u, 32u, 96u}));
        qiv::pcache::PcacheFlushCoordinator coord;
        size_t writes = 0u;
        auto write_cb = [&](const qiv::pcache::PcacheFlushBatch&) {
            ++writes;
            return true;
        };
        assert(coord.commit_batch(saved_second, write_cb));
        assert(!coord.commit_batch(saved_first, write_cb)); // Stale seq dropped
        qiv::pcache::PcacheFlushBatch seed{"/data/app/libearly.so", saved_second.cache_path, fp, 0ULL, {}};
        assert(!coord.commit_batch(seed, write_cb)); // Late empty seed dropped
        assert(writes == 1u);
    }

    // Same-path reload at a non-overlapping ASLR base evicts stale slot cleanly.
    {
        HotPcRegistry reload_reg;
        reload_reg.register_library("/data/app/librel.so", kColdBase, kColdBase + kLibSpan, fp, {});
        assert(reload_reg.record_hot_pc(kColdBase + 0x2000ULL));
        const auto exp = reload_reg.export_entries("/data/app/librel.so");
        reload_reg.register_library("/data/app/librel.so", kWarmBase, kWarmBase + kLibSpan, fp, exp);
        assert(reload_reg.library_count() == 1u);
        assert(!reload_reg.is_known_hot_pc(kColdBase + 0x2000ULL));
        assert(reload_reg.is_known_hot_pc(kWarmBase + 0x2000ULL));
    }

    // /proc/self/maps parser bounds, same-basename isolation, ARM64 preference, and partial-name rejection.
    constexpr std::string_view kMaps =
        "malformed-line\n"
        "7000000000-7000050000 r-xp 00010000 fd:01 10 /system/lib64/libc.so\n"
        "7a10000000-7a10040000 r-xp 00010000 fd:01 20 /system/lib64/arm64/libc.so\n"
        "7a10040000-7a10060000 r-xp 00050000 fd:01 20 /system/lib64/arm64/libc.so\n"
        "7f10000000-7f10010000 r--p 00000000 fd:01 1 /data/app/libgame.so\n"
        "7f10010000-7f10090000 r-xp 00010000 fd:01 1 /data/app/libgame.so\n"
        "7f10090000-7f100b0000 r-xp 00090000 fd:01 1 /data/app/libgame.so\n"
        "7b00000000-7b00040000 r-xp 00000000 fd:01 30 /data/app/lib/arm64-v8a/libfoobar.so\n"
        "7b10000000-7b10040000 r-xp 00000000 fd:01 31 /data/app/lib/arm64-v8a/mylibfoo.so\n"
        "zzzz-yyyy r-xp 00000000 00:00 0 /data/app/libgame.so\n";
    uint64_t base_out = 0ULL;
    uint64_t size_out = 0ULL;
    assert(qiv::pcache::parse_proc_maps_exec_range(kMaps, "/data/app/libgame.so", base_out, size_out));
    assert(base_out == 0x7F10010000ULL);
    assert(size_out == 0x000A0000ULL);
    assert(qiv::pcache::parse_proc_maps_exec_range(kMaps, "libc.so", base_out, size_out));
    assert(base_out == 0x7A10000000ULL);
    assert(size_out == 0x00060000ULL);
    assert(!qiv::pcache::parse_proc_maps_exec_range(kMaps, "libfoo.so", base_out, size_out));

    // Berberis ToHostProt converts guest PROT_EXEC to host PROT_READ (r--p): verify fallback.
    constexpr std::string_view kBerberisRoMaps =
        "7000000000-7000050000 r-xp 00010000 fd:01 10 /system/lib64/libc.so\n"
        "7a30000000-7a30010000 r--p 00000000 fd:01 20 /system/lib64/arm64/libc.so\n"
        "7a30010000-7a30080000 r--p 00010000 fd:01 20 /system/lib64/arm64/libc.so\n"
        "7a30080000-7a30090000 rw-p 00080000 fd:01 20 /system/lib64/arm64/libc.so\n"
        "728e000000-728e010000 r--p 00000000 fd:01 50 /data/user/0/app/cache/berberis_extract/libtest.so\n"
        "728e010000-728e040000 r--p 00010000 fd:01 50 /data/user/0/app/cache/berberis_extract/libtest.so\n"
        "728e040000-728e050000 rw-p 00040000 fd:01 50 /data/user/0/app/cache/berberis_extract/libtest.so\n";
    assert(qiv::pcache::parse_proc_maps_exec_range(
        kBerberisRoMaps, "/data/user/0/app/cache/berberis_extract/libtest.so", base_out, size_out));
    assert(base_out == 0x728E000000ULL);
    assert(size_out == 0x00040000ULL);
    assert(qiv::pcache::parse_proc_maps_exec_range(kBerberisRoMaps, "libc.so", base_out, size_out));
    assert(base_out == 0x7A30000000ULL);
    assert(size_out == 0x00080000ULL);

    // S3.4: Loaded offsets outside executable VA span or misaligned for ARM64 must return Corrupt.
    {
        const std::vector<PcacheEntry> bad_oob = {
            {0x1000ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
            {0x0010'0000ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
        };
        const auto oob_blob = qiv::pcache::serialize_pcache(fp, bad_oob);
        std::vector<PcacheEntry> out;
        assert(qiv::pcache::validate_and_load_pcache(
                   oob_blob.data(), oob_blob.size(), fp, out, 0x0010'0000ULL) ==
               PcacheLoadStatus::Corrupt);
        assert(out.empty());

        const std::vector<PcacheEntry> bad_align = {
            {0x1002ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
        };
        const auto align_blob = qiv::pcache::serialize_pcache(fp, bad_align);
        assert(qiv::pcache::validate_and_load_pcache(
                   align_blob.data(), align_blob.size(), fp, out, 0x0010'0000ULL) ==
               PcacheLoadStatus::Corrupt);
        assert(out.empty());

        assert(qiv::pcache::validate_and_load_pcache(
                   v2_blob.data(), v2_blob.size(), fp, out, 0x0010'0000ULL) ==
               PcacheLoadStatus::Hit);
        assert(out.size() == 2u);
    }

    // S3.4: Private directory checks (lstat real dir, calling UID, 0700, O_NOFOLLOW).
    {
        char tmpl[] = "/tmp/qiv_pcache_s34_XXXXXX";
        char* root_c = ::mkdtemp(tmpl);
        assert(root_c != nullptr);
        const std::filesystem::path root(root_c);
        assert(::chmod(root_c, 0700) == 0);

        std::string out_dir;
        assert(!qiv::pcache::pcache_prepare("", out_dir));
        assert(!qiv::pcache::pcache_prepare("relative/path", out_dir));
        assert(!qiv::pcache::pcache_prepare((root / ".." / "tmp").string(), out_dir));

        // Group-writable (0770) and world-writable (0777 / 1777) directories must be refused.
        const auto grp_dir = root / "grp770";
        assert(::mkdir(grp_dir.c_str(), 0700) == 0);
        assert(::chmod(grp_dir.c_str(), 0770) == 0);
        assert(!qiv::pcache::pcache_dir_is_private(grp_dir.c_str()));
        assert(!qiv::pcache::pcache_prepare(grp_dir.string(), out_dir));

        const auto world_dir = root / "world1777";
        assert(::mkdir(world_dir.c_str(), 0700) == 0);
        assert(::chmod(world_dir.c_str(), 01777) == 0);
        assert(!qiv::pcache::pcache_dir_is_private(world_dir.c_str()));
        assert(!qiv::pcache::pcache_prepare(world_dir.string(), out_dir));

        // Symlink pointing to a valid 0700 dir must be refused via lstat.
        const auto good_dir = root / "priv700";
        assert(::mkdir(good_dir.c_str(), 0700) == 0);
        assert(::chmod(good_dir.c_str(), 0700) == 0);
        const auto sym_dir = root / "sym_priv";
        assert(::symlink(good_dir.c_str(), sym_dir.c_str()) == 0);
        assert(!qiv::pcache::pcache_dir_is_private(sym_dir.c_str()));
        assert(!qiv::pcache::pcache_prepare(sym_dir.string(), out_dir));

        // Foreign UID must be refused (stat check + real /tmp when non-root).
        struct stat fake_st {};
        assert(::lstat(good_dir.c_str(), &fake_st) == 0);
        assert(qiv::pcache::pcache_stat_is_private(fake_st, ::geteuid()));
        assert(!qiv::pcache::pcache_stat_is_private(fake_st, ::geteuid() + 1u));
        if (::geteuid() != 0u) {
            assert(!qiv::pcache::pcache_dir_is_private("/tmp"));
            assert(!qiv::pcache::pcache_prepare("/tmp", out_dir));
        }

        // Valid 0700 app dir (including Android's "<app_dir>/code_cache" normalization) succeeds.
        const auto code_cache_dir = good_dir / "code_cache";
        assert(::mkdir(code_cache_dir.c_str(), 0700) == 0);
        assert(::chmod(code_cache_dir.c_str(), 02771) == 0);
        assert(qiv::pcache::pcache_prepare(code_cache_dir.string(), out_dir));
        assert(out_dir == (good_dir / "berberis_pcache").string());
        assert(qiv::pcache::pcache_dir_is_private(out_dir.c_str()));

        // Pre-existing group/world-writable or symlinked berberis_pcache subdir must be refused.
        const std::string saved_sub = out_dir;
        assert(::chmod(saved_sub.c_str(), 0770) == 0);
        assert(!qiv::pcache::pcache_prepare(good_dir.string(), out_dir));
        assert(out_dir.empty());
        assert(::chmod(saved_sub.c_str(), 0700) == 0);
        assert(qiv::pcache::pcache_prepare(good_dir.string(), out_dir));
        assert(out_dir == saved_sub);

        // O_NOFOLLOW and 0600 file checks on read_pcache_file_private.
        const auto good_file = std::filesystem::path(out_dir) / "good.pcache";
        const int gfd = ::open(good_file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        assert(gfd >= 0);
        assert(::write(gfd, v2_blob.data(), v2_blob.size()) == static_cast<ssize_t>(v2_blob.size()));
        ::close(gfd);
        std::vector<uint8_t> read_buf;
        bool exists = false;
        bool foreign = false;
        assert(qiv::pcache::read_pcache_file_private(good_file.c_str(), read_buf, exists, foreign));
        assert(exists && !foreign && read_buf == v2_blob);

        const auto sym_file = std::filesystem::path(out_dir) / "sym.pcache";
        assert(::symlink(good_file.c_str(), sym_file.c_str()) == 0);
        assert(!qiv::pcache::read_pcache_file_private(sym_file.c_str(), read_buf, exists, foreign));
        assert(!exists);

        assert(::chmod(good_file.c_str(), 0644) == 0);
        assert(!qiv::pcache::read_pcache_file_private(good_file.c_str(), read_buf, exists, foreign));
        assert(!exists);

        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
}

} // namespace

int main() {
    test_vk_wire_codec_roundtrip_and_bounds();
    test_pcache_v2_hot_registry_asan();
#ifdef VULKAN_H_
    {
        qiv::gfx::QivVkDispatchTable tbl{};
        assert(tbl.vkQueueSubmit == nullptr);
        assert(tbl.vkCmdBeginRendering == nullptr);
    }
#endif
    std::printf("[Linux VkCodec+Pcache ASan/UBSan] PASSED (codec round-trip + fuzz + pcache)\n");
    return 0;
}
