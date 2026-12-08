// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

namespace qiv::shell {

// Windows 11 Segoe Fluent Icons (C:\Windows\Fonts\SegoeIcons.ttf) UTF-8 PUA glyphs (0xE700..0xF8FF).
namespace icons {

inline constexpr const char* kEdit         = "\xEE\x9C\x8F"; // U+E70F
inline constexpr const char* kAdd          = "\xEE\x9C\x90"; // U+E710
inline constexpr const char* kCancel       = "\xEE\x9C\x91"; // U+E711
inline constexpr const char* kMore         = "\xEE\x9C\x92"; // U+E712
inline constexpr const char* kSettings     = "\xEE\x9C\x93"; // U+E713
inline constexpr const char* kPin          = "\xEE\x9C\x98"; // U+E718
inline constexpr const char* kStore        = "\xEE\x9C\x99"; // U+E719
inline constexpr const char* kStop         = "\xEE\x9C\x9A"; // U+E71A
inline constexpr const char* kSearch       = "\xEE\x9C\xA1"; // U+E721
inline constexpr const char* kCamera       = "\xEE\x9C\xA2"; // U+E722
inline constexpr const char* kBack         = "\xEE\x9C\xAB"; // U+E72B
inline constexpr const char* kRefresh      = "\xEE\x9C\xAC"; // U+E72C
inline constexpr const char* kCheck        = "\xEE\x9C\xBE"; // U+E73E
inline constexpr const char* kBackToWindow = "\xEE\x9C\xBF"; // U+E73F
inline constexpr const char* kFullscreen   = "\xEE\x9D\x80"; // U+E740
inline constexpr const char* kApps         = "\xEE\x9D\x8C"; // U+E74C
inline constexpr const char* kTrash        = "\xEE\x9D\x8D"; // U+E74D
inline constexpr const char* kMute         = "\xEE\x9D\x8F"; // U+E74F
inline constexpr const char* kKeyboard     = "\xEE\x9D\xA5"; // U+E765
inline constexpr const char* kPlay         = "\xEE\x9D\xA8"; // U+E768
inline constexpr const char* kChevronLeft  = "\xEE\x9D\xAB"; // U+E76B
inline constexpr const char* kChevronRight = "\xEE\x9D\xAC"; // U+E76C
inline constexpr const char* kTheme        = "\xEE\x9E\x93"; // U+E793
inline constexpr const char* kRotate       = "\xEE\x9E\xAD"; // U+E7AD
inline constexpr const char* kPower        = "\xEE\x9F\xA8"; // U+E7E8
inline constexpr const char* kHome         = "\xEE\xA0\x8F"; // U+E80F
inline constexpr const char* kAim          = "\xEE\xA0\x9D"; // U+E81D
inline constexpr const char* kInstall      = "\xEE\xA2\x96"; // U+E896
inline constexpr const char* kCopy         = "\xEE\xA3\x88"; // U+E8C8
inline constexpr const char* kDevices      = "\xEE\xA3\xAA"; // U+E8EA
inline constexpr const char* kVolDown      = "\xEE\xA6\x93"; // U+E993
inline constexpr const char* kVolUp        = "\xEE\xA6\x95"; // U+E995

} // namespace icons

// Returns the Segoe Fluent Icon glyph when SegoeIcons.ttf was merged into the atlas,
// or a crisp ASCII fallback label when running on systems without SegoeIcons.ttf.
[[nodiscard]] constexpr const char* icon_or_fallback(
    bool has_segoe_icons,
    const char* glyph,
    const char* fallback) noexcept {
    return has_segoe_icons ? glyph : fallback;
}

} // namespace qiv::shell
