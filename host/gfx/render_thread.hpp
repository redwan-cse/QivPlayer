// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_asg.hpp"
#include "gfx/angle_backend.hpp"

#include <cstdint>

namespace qiv::gfx {

// 1:1 per-context host RenderThread handler decoding emugen renderControl_qiv, egl_qiv,
// and gles2_qiv packets directly into AngleBackend with zero CPU readbacks and 0% idle CPU.
class AngleRenderSession final : public qiv::devices::IAsgContextHandler {
public:
    explicit AngleRenderSession(AngleBackend& backend) noexcept : backend_(backend) {}

    void run(qiv::devices::AsgContextChannel& channel) override;

private:
    AngleBackend& backend_;
};

} // namespace qiv::gfx
