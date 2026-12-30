// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android HWC3 (IComposer / IComposerClient) client adapter bridging QivHwc3Composer
// to host AngleBackend::post_color_buffer (rcPostColorBuffer) over /dev/qiv_asg.

#include "composer.hpp"
#include "../gralloc/qiv_gralloc_handle.h"
#include "qiv_asg_client.hpp"

#include <cutils/native_handle.h>
#include <log/log.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <thread>

namespace qiv::hwc3 {

ComposerCallbacks make_asg_composer_callbacks() {
    ComposerCallbacks cbs{};
    cbs.post_color_buffer = [](const ColorBufferRef& target) -> int32_t {
        if (!target.valid()) {
            return -1;
        }
        auto conn = qiv::guest_gfx::acquire_process_asg_connection();
        if (!conn) {
            return -1;
        }
        if (conn->rc().rcOpenColorBufferQiv(
                &conn->rc(),
                target.host_handle,
                target.token.data(),
                static_cast<uint32_t>(target.token.size())) != 0) {
            if (conn->host_aborted()) {
                ALOGW("QivComposer3: ASG connection aborted on rcOpenColorBufferQiv; restarting display stack");
                ::_exit(1);
            }
            return -1;
        }
        const int32_t rc = conn->rc().rcPostColorBuffer(&conn->rc(), target.host_handle);
        if (conn->host_aborted()) {
            ALOGW("QivComposer3: ASG connection aborted on rcPostColorBuffer; restarting display stack");
            ::_exit(1);
        }
        conn->rc().rcCloseColorBuffer(&conn->rc(), target.host_handle);
        return rc;
    };
    // rcPostColorBuffer completes synchronously before returning; emit a real already-signaled
    // Linux sync_file fd via /dev/qiv_asg so SurfaceFlinger receives valid PresentFences
    // without allocating any host SyncObj or consuming kernel pending-fence quota.
    cbs.create_sync_fence = []() -> int {
        auto conn = qiv::guest_gfx::acquire_process_asg_connection();
        if (!conn) {
            return -1;
        }
        return conn->create_sync_fence(0ULL, QIV_ASG_SYNC_FLAG_SIGNALED);
    };
    return cbs;
}

bool extract_gralloc_color_buffer(const native_handle_t* raw, ColorBufferRef& out) noexcept {
    out = ColorBufferRef{};
    if (raw == nullptr || raw->numInts != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (raw->numFds != 0 && raw->numFds != 1)) {
        return false;
    }
    QivGrallocHandle qh{};
    qh.version = raw->version;
    qh.num_fds = raw->numFds;
    qh.num_ints = raw->numInts;
    qh.shadow_fd = (raw->numFds == 1) ? raw->data[0] : -1;
    std::memcpy(&qh.magic, &raw->data[raw->numFds], static_cast<size_t>(raw->numInts) * sizeof(uint32_t));
    if (!qiv_gralloc_handle_is_valid(&qh)) {
        return false;
    }
    out.host_handle = qh.host_handle;
    std::memcpy(out.token.data(), qh.cb_token, out.token.size());
    return out.valid();
}

} // namespace qiv::hwc3
