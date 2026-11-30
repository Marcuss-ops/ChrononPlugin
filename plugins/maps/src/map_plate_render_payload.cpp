// Payload normalisation and fail-closed validation of the native map renderer.
// Split out of map_plate_render.cpp.

#include "chrononplugin/maps/map_plate_render.hpp"

#include "map_plate_render_internal.hpp"

#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "chrononplugin/maps/geojson.hpp"
#include "chrononplugin/maps/map_camera.hpp"
#include "chrononplugin/maps/map_label_render.hpp"
#include "chrononplugin/maps/map_plate_raster.hpp"
#include "chrononplugin/maps/map_route_render.hpp"

namespace chrononplugin::maps::map_plate_detail {

/// Parses the planner's declared pin accent, a #RRGGBB hex value, into its
/// channels. Anything else is refused by name: a pin the renderer cannot color
/// as requested must not be drawn in a color nobody asked for.
[[nodiscard]] bool parse_hex_rgb(const std::string& value, int& r, int& g,
                                 int& b) {
    if (value.size() != 7 || value.front() != '#') return false;
    const auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    const int hi = hex(value[1]);
    const int lo = hex(value[2]);
    const int hi2 = hex(value[3]);
    const int lo2 = hex(value[4]);
    const int hi3 = hex(value[5]);
    const int lo3 = hex(value[6]);
    if (hi < 0 || lo < 0 || hi2 < 0 || lo2 < 0 || hi3 < 0 || lo3 < 0)
        return false;
    r = hi * 16 + lo;
    g = hi2 * 16 + lo2;
    b = hi3 * 16 + lo3;
    return true;
}

std::string normalized_place(std::string value) {
    std::string out;
    out.reserve(value.size());
    for (const unsigned char ch : value) {
        if (std::isspace(ch) || ch == '-' || ch == '_') continue;
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (out == "italia") return "italy";
    if (out == "milan") return "milano";
    if (out == "lombardy") return "lombardia";
    if (out == "tuscany") return "toscana";
    return out;
}

bool feature_name_matches(const GeoFeature& feature, const std::string& place,
                          const std::vector<std::string>& keys) {
    for (const auto& key : keys) {
        const auto it = feature.properties.find(key);
        if (it != feature.properties.end() &&
            normalized_place(it->second) == place) return true;
    }
    return false;
}

bool load_named_place(const std::string& catalog, const std::string& requested,
                      std::vector<GeoPolygon>& polygons, PlaceViewport& viewport,
                      int width, int height, std::string& error) {
    std::string place = normalized_place(requested);
    const std::size_t comma = place.find(',');
    if (comma != std::string::npos) place.resize(comma);
    const std::vector<std::pair<std::string, std::vector<std::string>>> sources{
        {catalog + "/ne_50m_admin_0_countries.geojson", {"ADMIN", "NAME"}},
        {catalog + "/italy_admin/geoBoundaries_ITA_ADM3.simplified.geojson", {"shapeName"}},
        {catalog + "/italy_admin/geoBoundaries_ITA_ADM2.simplified.geojson", {"shapeName"}},
        {catalog + "/italy_admin/geoBoundaries_ITA_ADM1.simplified.geojson", {"shapeName"}},
    };
    try {
        for (const auto& [path, keys] : sources) {
            std::shared_ptr<const GeoFeatureCollection> collection;
            try {
                collection = load_geojson_file_cached(path);
            } catch (const std::exception&) {
                continue;
            }
            for (const auto& feature : collection->features) {
                if (!feature_name_matches(feature, place, keys)) continue;
                polygons = feature.polygons;
            double min_lon = 180.0, max_lon = -180.0;
            double min_lat = 90.0, max_lat = -90.0;
            for (const auto& polygon : polygons) {
                if (polygon.rings.empty()) continue;
                for (const auto& point : polygon.rings.front()) {
                    min_lon = std::min(min_lon, point[0]);
                    max_lon = std::max(max_lon, point[0]);
                    min_lat = std::min(min_lat, point[1]);
                    max_lat = std::max(max_lat, point[1]);
                }
            }
                if (polygons.empty() || min_lon >= max_lon || min_lat >= max_lat) {
                    error = "place '" + requested + "' has no drawable boundary";
                    return false;
                }
                const auto mercator_y = [](double lat) {
                const double clamped = std::clamp(lat, -85.05112878, 85.05112878);
                const double radians = clamped * 3.14159265358979323846 / 180.0;
                return (1.0 - std::asinh(std::tan(radians)) / 3.14159265358979323846) * 0.5;
            };
                const double span_x = (max_lon - min_lon) / 360.0;
                const double span_y = std::abs(mercator_y(max_lat) - mercator_y(min_lat));
                const double fit_x = (width * 0.78) / (256.0 * span_x);
                const double fit_y = (height * 0.82) / (256.0 * span_y);
                viewport.fit_zoom = std::clamp(std::log2(std::min(fit_x, fit_y)), 0.0, 18.0);
                const double north_y = mercator_y(max_lat);
                const double south_y = mercator_y(min_lat);
                const double center_y = (north_y + south_y) * 0.5;
                const double center_lat = std::atan(std::sinh(
                3.14159265358979323846 * (1.0 - 2.0 * center_y))) *
                180.0 / 3.14159265358979323846;
                viewport.anchor = {center_lat, (min_lon + max_lon) * 0.5};
                return true;
            }
        }
    } catch (const std::exception& exc) {
        error = "cannot resolve map_place '" + requested + "': " + exc.what();
        return false;
    }
    error = "map_place '" + requested + "' was not found in the local country or Italy administrative boundary catalogs";
    return false;
}

void draw_named_place_fill(cv::Mat& frame, const std::vector<GeoPolygon>& polygons,
                           std::pair<double, double> anchor, double zoom,
                           double progress) {
    if (frame.empty() || polygons.empty()) return;
    cv::Mat mask(frame.size(), CV_8UC1, cv::Scalar(0));
    for (const auto& polygon : polygons) {
        for (std::size_t ring = 0; ring < polygon.rings.size(); ++ring) {
            std::vector<cv::Point> points;
            for (const auto& coordinate : polygon.rings[ring]) {
                const auto [x, y] = geo_to_screen(coordinate[1], coordinate[0], anchor,
                    zoom, frame.cols, frame.rows);
                points.emplace_back(x, y);
            }
            if (points.size() < 3) continue;
            cv::fillPoly(mask, std::vector<std::vector<cv::Point>>{points},
                         cv::Scalar(ring == 0 ? 255 : 0), cv::LINE_AA);
        }
    }
    const double alpha = 0.48 * std::clamp(progress, 0.0, 1.0);
    cv::Mat color(frame.size(), CV_8UC3, cv::Scalar(54, 92, 226));
    cv::Mat blended;
    cv::addWeighted(frame, 1.0 - alpha, color, alpha, 0.0, blended);
    blended.copyTo(frame, mask);
    cv::Mat edge(frame.size(), CV_8UC1, cv::Scalar(0));
    cv::Canny(mask, edge, 60, 140);
    cv::Mat outline(frame.size(), CV_8UC3, cv::Scalar(255, 180, 84));
    outline.copyTo(frame, edge);
}

/// normalize_map_pins: one stop per coordinate (round-4 key), fail-closed
/// above the five-stop route budget.
bool normalize_pins(const nlohmann::json& raw_pins, std::vector<Pin>& pins,
                    std::string& error, bool allow_unlabelled) {
    if (!raw_pins.is_array()) {
        error = "pins must be an array";
        return false;
    }
    std::set<std::pair<long, long>> seen;
    for (const auto& raw : raw_pins) {
        Pin pin;
        if (!raw.contains("latitude") || !raw.contains("longitude")) {
            error = "every pin requires latitude and longitude";
            return false;
        }
        pin.lat = raw.at("latitude").get<double>();
        pin.lon = raw.at("longitude").get<double>();
        pin.id = raw.value("id", "");
        if (raw.contains("color") && !raw.at("color").is_null()) {
            const std::string color = raw.at("color").get<std::string>();
            int r = 0, g = 0, b = 0;
            if (!parse_hex_rgb(color, r, g, b)) {
                error = "pin '" + pin.id +
                        "' color must be a #RRGGBB hex value, got '" + color +
                        "'";
                return false;
            }
            pin.has_color = true;
            pin.color_r = r;
            pin.color_g = g;
            pin.color_b = b;
        }
        const std::string label = raw.value("label", "");
        pin.text = label.empty() ? pin.id : label;
        if (pin.text.empty() && !allow_unlabelled) {
            error = "every pin requires a label or id";
            return false;
        }
        const auto key = std::make_pair(
            std::lround(pin.lat * 1e4), std::lround(pin.lon * 1e4));
        if (seen.insert(key).second) {
            pins.push_back(std::move(pin));
        }
    }
    if (pins.empty() && !allow_unlabelled) {
        error = "the map plate requires at least one pin";
        return false;
    }
    if (pins.size() > 5) {
        error = "map group exceeds the five-stop route budget; the planner must "
                "split it (the renderer never silently drops a grounded place)";
        return false;
    }
    return true;
}

/// Structural validation of the per-pin spoken timing block. The producer sends
/// {id, start_s, duration_s} per grounded place (PipelineGen
/// MapPinTimingPayload); anything else is refused by name.
[[nodiscard]] bool validate_pin_timing(const nlohmann::json& payload,
                                       std::string& error) {
    const auto it = payload.find("pin_timing");
    if (it == payload.end() || it->is_null()) {
        return true;
    }
    if (!it->is_array()) {
        error = "pin_timing must be an array";
        return false;
    }
    std::set<std::string> seen;
    for (const auto& entry : *it) {
        if (!entry.is_object()) {
            error = "every pin_timing entry must be an object";
            return false;
        }
        for (auto field = entry.begin(); field != entry.end(); ++field) {
            if (field.key() != "id" && field.key() != "start_s" &&
                field.key() != "duration_s") {
                error = "unsupported pin_timing field: " + field.key();
                return false;
            }
        }
        if (!entry.contains("id") || !entry.at("id").is_string() ||
            entry.at("id").get<std::string>().empty()) {
            error = "every pin_timing entry requires a non-empty id";
            return false;
        }
        if (!seen.insert(entry.at("id").get<std::string>()).second) {
            error = "pin_timing repeats pin " + entry.at("id").get<std::string>();
            return false;
        }
        for (const char* key : {"start_s", "duration_s"}) {
            if (!entry.contains(key) || !entry.at(key).is_number() ||
                !std::isfinite(entry.at(key).get<double>()) ||
                entry.at(key).get<double>() < 0.0) {
                error = std::string("pin_timing.") + key +
                        " must be a finite non-negative number";
                return false;
            }
        }
    }
    return true;
}

/// Projects the validated timing block onto the normalized pins. Called after
/// normalize_pins, so a schedule for a place the renderer will not draw (a
/// duplicate coordinate, or an unknown id) is refused instead of silently
/// ignored.
[[nodiscard]] bool apply_pin_timing(const nlohmann::json& payload,
                                    std::vector<Pin>& pins, std::string& error) {
    const auto it = payload.find("pin_timing");
    if (it == payload.end() || it->is_null() || it->empty()) {
        return true;
    }
    for (const auto& entry : *it) {
        const std::string id = entry.at("id").get<std::string>();
        bool matched = false;
        for (auto& pin : pins) {
            if (pin.id != id && pin.text != id) {
                continue;
            }
            pin.timing_start_us = static_cast<std::int64_t>(
                std::llround(entry.at("start_s").get<double>() * 1'000'000.0));
            pin.timing_duration_us = static_cast<std::int64_t>(
                std::llround(entry.at("duration_s").get<double>() * 1'000'000.0));
            matched = true;
            break;
        }
        if (!matched) {
            error = "pin_timing references a place the renderer does not draw: " + id;
            return false;
        }
    }
    return true;
}

[[nodiscard]] const char* catalog_dir() {
    if (const char* env = std::getenv("CHRONON_MAPS_CATALOG_DIR")) {
        return env;
    }
#ifdef CHRONON_MAPS_CATALOG_DIR_DEFAULT
    return CHRONON_MAPS_CATALOG_DIR_DEFAULT;
#else
    return "";
#endif
}

/// The payload keys the renderer knows. Keys outside this set are refused:
/// the renderer never ignores a field it does not understand.
///
///  * metadata (map_group, composition_family, ...) are planning provenance
///    and carry no pixel semantics: accepted and recorded by the consumer;
///  * semantic keys must state what the native subset certifies, otherwise
///    the request is refused with kNotImplemented — never approximated.
[[nodiscard]] bool known_payload_keys(const nlohmann::json& payload,
                                      std::string& error) {
    static const std::set<std::string> kKnown = {
        // media contract
        "width", "height", "fps_num", "fps_den", "duration_us",
        // planning provenance (no pixel semantics)
        "plate_id", "map_group", "map_group_strategy", "composition_family",
        "composition_fallback", "typography",
        // semantics, verified below
        "pins", "pin_timing", "encoder_profile", "sampler",
        "camera_animation", "label_animation", "map_animation", "basemap",
        "route_timing", "country_context", "area_glow_radius_km",
        "camera_anchor", "camera_start_zoom", "camera_end_zoom",
        "camera_motion_duration_us", "map_level",
        "map_place", "show_location_tag", "show_text",
        "map_preset",
        "territory_feature", "territory_geojson", "territory_subtitle",
        "country_feature", "timeline_label", "mountain_overlay_asset",
        "data", "documentary_finish", "route_altitudes_m",
    };
    for (auto it = payload.begin(); it != payload.end(); ++it) {
        if (kKnown.find(it.key()) == kKnown.end()) {
            error = "payload field outside the native map subset: " + it.key();
            return false;
        }
    }
    return true;
}

/// Pin-level fields follow the same rule as the payload: only the fields the
/// renderer actually draws are known. `color` joined the set when the accent
/// port landed: the base flyover and the city-network node now paint the
/// declared accent. Cards and subtitles stay refused by name — the renderer
/// never silently ignores a field it does not draw.
[[nodiscard]] bool known_pin_keys(const nlohmann::json& payload,
                                  std::string& error) {
    static const std::set<std::string> kKnownPinKeys = {
        "id", "label", "latitude", "longitude", "color",
    };
    const auto& pins = payload.find("pins");
    if (pins == payload.end()) {
        return true;
    }
    for (const auto& raw : *pins) {
        if (!raw.is_object()) {
            continue;  // shape errors belong to normalize_pins
        }
        for (auto it = raw.begin(); it != raw.end(); ++it) {
            if (kKnownPinKeys.find(it.key()) == kKnownPinKeys.end()) {
                error = "pin field outside the native map subset: " + it.key();
                return false;
            }
        }
    }
    return true;
}

/// Semantic fields the native subset does not certify yet: any non-default
/// value is refused by name (the port adds them one parity gate at a time).
[[nodiscard]] bool supported_semantics(const nlohmann::json& payload,
                                       std::string& error) {
    const std::string map_animation = payload.value("map_animation", "");
    const bool has_map_place = payload.contains("map_place") &&
        payload.at("map_place").is_string() &&
        !payload.at("map_place").get<std::string>().empty();
    if (supported_map_animations().find(map_animation) ==
        supported_map_animations().end()) {
        error = "map composition '" + map_animation +
                "' is not ported natively yet";
        return false;
    }
    if (map_animation == "country_spotlight_reveal" && !has_map_place) {
        error = "country_spotlight_reveal requires map_place";
        return false;
    }
    if (map_animation == "data_choropleth_reveal" ||
        map_animation == "data_bars_reveal") {
        const auto data_it = payload.find("data");
        if (data_it == payload.end() || !data_it->is_object()) {
            error = map_animation + " requires a data object";
            return false;
        }
        const auto& data = *data_it;
        static const std::set<std::string> kDataKeys = {
            "title", "prefix", "unit", "scheme", "labels", "legend", "min",
            "max", "values"};
        for (auto it = data.begin(); it != data.end(); ++it) {
            if (kDataKeys.find(it.key()) == kDataKeys.end()) {
                error = "unsupported data field: " + it.key();
                return false;
            }
        }
        const auto values_it = data.find("values");
        if (values_it == data.end() || !values_it->is_object() ||
            values_it->empty()) {
            error = "data.values must be a non-empty object";
            return false;
        }
        for (auto it = values_it->begin(); it != values_it->end(); ++it) {
            if (!it.value().is_number() ||
                !std::isfinite(it.value().get<double>())) {
                error = "data.values must contain finite numbers";
                return false;
            }
        }
        for (const char* key : {"title", "prefix", "unit"}) {
            if (data.contains(key) && !data.at(key).is_string()) {
                error = std::string("data.") + key + " must be a string";
                return false;
            }
        }
        const std::string scheme = data.value("scheme", "heat");
        static const std::set<std::string> kSchemes = {
            "reds", "blues", "greens", "heat", "purples", "diverging"};
        if (data.contains("scheme") &&
            (!data.at("scheme").is_string() ||
             kSchemes.find(scheme) == kSchemes.end())) {
            error = "data.scheme must be reds, blues, greens, heat, purples or diverging";
            return false;
        }
        const std::string labels = data.value("labels", "both");
        static const std::set<std::string> kLabels = {
            "name", "value", "both", "none"};
        if (data.contains("labels") &&
            (!data.at("labels").is_string() ||
             kLabels.find(labels) == kLabels.end())) {
            error = "data.labels must be name, value, both or none";
            return false;
        }
        if (data.contains("legend") && !data.at("legend").is_boolean()) {
            error = "data.legend must be a boolean";
            return false;
        }
        for (const char* key : {"min", "max"}) {
            if (data.contains(key) &&
                (!data.at(key).is_number() ||
                 !std::isfinite(data.at(key).get<double>()))) {
                error = std::string("data.") + key + " must be a finite number";
                return false;
            }
        }
        if (data.contains("min") && data.contains("max") &&
            data.at("min").get<double>() >= data.at("max").get<double>()) {
            error = "data.min must be lower than data.max";
            return false;
        }
    }
    if (!validate_pin_timing(payload, error)) {
        return false;
    }
    if (payload.contains("route_timing")) {
        const auto& timing = payload.at("route_timing");
        if (!timing.is_object() || !timing.contains("start_us") ||
            !timing.contains("travel_us") ||
            timing.value("start_us", std::int64_t{-1}) < 0 ||
            timing.value("travel_us", std::int64_t{0}) <= 0) {
            error = "route_timing requires non-negative start_us and positive travel_us";
            return false;
        }
        for (auto it = timing.begin(); it != timing.end(); ++it) {
            if (it.key() != "start_us" && it.key() != "travel_us") {
                error = "unsupported route_timing field: " + it.key();
                return false;
            }
        }
    }
    if (payload.contains("country_context")) {
        error = "country_context map tours are not ported natively yet";
        return false;
    }
    const std::string camera_animation = payload.value("camera_animation", "slow_approach");
    if (supported_map_camera_animations().count(camera_animation) == 0) {
        error = "camera_animation must be slow_approach or exponential_dive";
        return false;
    }
    if (payload.contains("map_place") && !has_map_place) {
        error = "map_place must be a non-empty place name";
        return false;
    }
    if (map_animation == "territory_glow_reveal" && !has_map_place &&
        (!payload.contains("territory_feature") ||
         !payload.at("territory_feature").is_string())) {
        error = "territory_glow_reveal requires territory_feature";
        return false;
    }
    if (map_animation == "area_glow_pulse" && !has_map_place &&
        (!std::isfinite(payload.value("area_glow_radius_km", 0.0)) ||
         payload.value("area_glow_radius_km", 0.0) <= 0.0)) {
        error = "area_glow_pulse requires a positive area_glow_radius_km";
        return false;
    }
    if ((map_animation == "continental_atlas" ||
         map_animation == "historic_location_timeline") &&
        !has_map_place &&
        (!payload.contains("country_feature") ||
         !payload.at("country_feature").is_string())) {
        error = map_animation + " requires country_feature";
        return false;
    }
    if (map_animation == "mountain_ridge_callout" && !has_map_place &&
        (!payload.contains("mountain_overlay_asset") ||
         !payload.at("mountain_overlay_asset").is_string())) {
        error = "mountain_ridge_callout requires mountain_overlay_asset";
        return false;
    }
    if (map_animation == "historic_location_timeline" && !has_map_place &&
        (!payload.contains("timeline_label") ||
         !payload.at("timeline_label").is_string())) {
        error = "historic_location_timeline requires timeline_label";
        return false;
    }
    if ((map_animation == "satellite_scan_reveal" ||
         map_animation == "territory_flood_fill" ||
         map_animation == "territory_tactical_fill" ||
         map_animation == "territory_extrusion" ||
         map_animation == "volumetric_laser_scan" ||
         map_animation == "vector_particle_flow" ||
         map_animation == "dark_mirror_diorama" ||
         map_animation == "voronoi_heat_contours" ||
         map_animation == "holographic_postfx") && !has_map_place &&
        (!payload.contains("territory_feature") ||
         !payload.at("territory_feature").is_string())) {
        error = map_animation + " requires territory_feature";
        return false;
    }
    if (payload.contains("territory_geojson") &&
        (!payload.at("territory_geojson").is_string() ||
         payload.at("territory_geojson").get<std::string>().empty())) {
        error = "territory_geojson must be a non-empty path";
        return false;
    }
    if (payload.contains("territory_subtitle") &&
        !payload.at("territory_subtitle").is_string()) {
        error = "territory_subtitle must be a string";
        return false;
    }
    const bool territory_composition =
        map_animation == "territory_glow_reveal" ||
        map_animation == "satellite_scan_reveal" ||
        map_animation == "territory_flood_fill" ||
        map_animation == "territory_tactical_fill" ||
        map_animation == "territory_extrusion" ||
        map_animation == "volumetric_laser_scan" ||
        map_animation == "vector_particle_flow" ||
        map_animation == "dark_mirror_diorama" ||
        map_animation == "voronoi_heat_contours" ||
        map_animation == "holographic_postfx";
    if (payload.contains("territory_geojson") && !territory_composition && !has_map_place) {
        error = "territory_geojson is only supported by territory compositions";
        return false;
    }
    if (payload.contains("territory_subtitle") &&
        map_animation != "territory_tactical_fill") {
        error = "territory_subtitle is only supported by territory_tactical_fill";
        return false;
    }
    if (map_animation == "city_network_expansion" && !has_map_place && payload.contains("pins") &&
        payload.at("pins").size() < 2) {
        error = "city_network_expansion requires at least two pins";
        return false;
    }
    if (payload.contains("documentary_finish") &&
        !payload.at("documentary_finish").is_object()) {
        error = "documentary_finish must be an object";
        return false;
    }
    const std::string basemap = payload.value("basemap", "");
    if (!basemap.empty() && supported_map_basemaps().count(basemap) == 0) {
        error = "basemap '" + basemap + "' is not available natively: the "
                "native renderer supports Esri World Topo Map, World Imagery "
                "and chronon_editorial";
        return false;
    }
    return true;
}
}  // namespace chrononplugin::maps::map_plate_detail
