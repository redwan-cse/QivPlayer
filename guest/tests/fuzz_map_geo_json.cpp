// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/map_tile_math.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        return 0;
    }

    const std::string_view sv(reinterpret_cast<const char*>(data), size);
    (void)qiv::app::is_allowed_map_geo_url(sv);
    (void)qiv::app::encode_query_component(sv);
    (void)qiv::app::parse_nominatim_search_json(sv);
    (void)qiv::app::parse_ip_geo_json(sv);

    if (size >= 20u) {
        double lat = 0.0;
        double lon = 0.0;
        int32_t z = 0;
        std::memcpy(&lat, data, sizeof(lat));
        std::memcpy(&lon, data + 8u, sizeof(lon));
        std::memcpy(&z, data + 16u, sizeof(z));
        const auto px = qiv::app::lat_lon_to_world_px(lat, lon, z);
        (void)qiv::app::world_px_to_lat_lon(px.x, px.y, z);
        (void)qiv::app::wrap_tile_x(z, z);
    }
    return 0;
}
