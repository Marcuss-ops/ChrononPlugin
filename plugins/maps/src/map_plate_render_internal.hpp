#pragma once

// Private to plugins/maps: the closed encoder contract and the payload
// normalisation shared by the map-plate render pipeline. map_plate_render.cpp
// is split into encoder/payload/pipeline translation units; only these entities
// cross the split. This header is not part of the public plugin contract.

#include "chrononplugin/maps/geo_feature.hpp"
#include "chrononplugin/maps/map_plate_render.hpp"

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace chrononplugin::maps::map_plate_detail {

/// The closed encoder profiles the product accepts (mirrors
/// render_dynamic_map_overlay.resolve_encoder_profile, exact tuples only).
struct EncoderProfile {
    std::string codec;
    bool gpu = false;
    std::string preset;
    int quality = 0;
};

bool resolve_encoder_profile(const nlohmann::json& profile, EncoderProfile& out,
                             std::string& error);

/// render_dynamic_map_overlay.encoder_arguments (exact argument order).
std::vector<std::string> encoder_arguments(const EncoderProfile& profile);

/// Shell single-quote escaping for the ffmpeg command line.
[[nodiscard]] std::string shell_quote(const std::string& value);

/// The rawvideo-in / H.264-out ffmpeg invocation writing `staged_video`.
[[nodiscard]] std::string map_plate_ffmpeg_command(
    const MapPlateRequest& request, int fps_num, int fps_den,
    const EncoderProfile& profile, const std::string& staged_video);

[[nodiscard]] double seconds_since(std::chrono::steady_clock::time_point start);

struct Pin {
    std::string text;
    double lat = 0.0;
    double lon = 0.0;
    // Grounded identity, used to match a per-pin spoken timing entry. Empty
    // when the payload carries no id (the label is then the identity).
    std::string id;
    // Per-pin spoken activation window, in clip-relative microseconds. A
    // negative start means "no explicit window": the pin is drawn from the
    // first frame, exactly as before the port.
    std::int64_t timing_start_us = -1;
    std::int64_t timing_duration_us = 0;
    // Declared accent color (#RRGGBB from the planner) already converted to the
    // renderer's BGR order. Absent keeps the certified white, so a plan that
    // carries no accent renders exactly as it did before the port.
    bool has_color = false;
    int color_b = 255;
    int color_g = 255;
    int color_r = 255;
};

struct PlaceViewport {
    std::pair<double, double> anchor{0.0, 0.0};
    double fit_zoom = 5.2;
};

std::string normalized_place(std::string value);

bool feature_name_matches(const GeoFeature& feature, const std::string& place,
                          const std::vector<std::string>& keys);

bool load_named_place(const std::string& catalog, const std::string& requested,
                      std::vector<GeoPolygon>& polygons, PlaceViewport& viewport,
                      int width, int height, std::string& error);

void draw_named_place_fill(cv::Mat& frame, const std::vector<GeoPolygon>& polygons,
                           std::pair<double, double> anchor, double zoom,
                           double progress);

/// normalize_map_pins: one stop per coordinate (round-4 key), fail-closed
/// above the five-stop route budget.
bool normalize_pins(const nlohmann::json& raw_pins, std::vector<Pin>& pins,
                    std::string& error, bool allow_unlabelled = false);

/// Structural validation of the per-pin spoken timing block: an array of
/// {id, start_s, duration_s} with finite non-negative times and no unknown
/// key. Ids are matched against the normalized pins by apply_pin_timing.
[[nodiscard]] bool validate_pin_timing(const nlohmann::json& payload,
                                       std::string& error);

/// Projects the validated timing block onto the normalized pins. A pin with no
/// entry keeps timing_start_us = -1 (drawn from the first frame). An entry that
/// names a pin the renderer will not draw is refused: the renderer never
/// accepts a schedule it cannot honour.
[[nodiscard]] bool apply_pin_timing(const nlohmann::json& payload,
                                    std::vector<Pin>& pins, std::string& error);

[[nodiscard]] const char* catalog_dir();

/// The payload keys the renderer knows. Keys outside this set are refused: the
/// renderer never ignores a field it does not understand.
[[nodiscard]] bool known_payload_keys(const nlohmann::json& payload,
                                      std::string& error);

/// Pin-level fields follow the same rule as the payload: only the grounded
/// place identity is known.
[[nodiscard]] bool known_pin_keys(const nlohmann::json& payload,
                                  std::string& error);

/// Semantic fields the native subset does not certify yet: any non-default
/// value is refused by name (the port adds them one parity gate at a time).
[[nodiscard]] bool supported_semantics(const nlohmann::json& payload,
                                       std::string& error);

}  // namespace chrononplugin::maps::map_plate_detail
