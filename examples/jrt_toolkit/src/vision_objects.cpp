#include "jrt/vision/objects.hpp"

#include <cmath>
#include <cstdio>

#include "jrt/json.hpp"

namespace jrt::vision {

std::optional<DetFrame> parse_detections(std::string_view text, size_t max_dets) {
    auto v = json::parse(text);
    if (!v || v->kind != json::Value::Kind::Object) return std::nullopt;
    DetFrame f;
    f.t_ns = int64_t(v->number_or("t_ns", 0));
    f.w = int(v->number_or("w", 0));
    f.h = int(v->number_or("h", 0));
    if (f.w <= 0 || f.h <= 0 || f.w > 16384 || f.h > 16384) return std::nullopt;
    const json::Value* dets = v->get("dets");
    if (!dets || !dets->is_array() || dets->arr.size() > max_dets) return std::nullopt;
    for (const json::Value& d : dets->arr) {
        const json::Value* box = d.get("box");
        if (!box || !box->is_array() || box->arr.size() != 4) return std::nullopt;
        for (const auto& c : box->arr)
            if (!c.is_number()) return std::nullopt;
        Det det;
        det.box = {float(box->arr[0].num), float(box->arr[1].num), float(box->arr[2].num),
                   float(box->arr[3].num)};
        if (!(det.box.x1 > det.box.x0 && det.box.y1 > det.box.y0)) return std::nullopt;
        det.score = float(d.number_or("score", 1.0));
        det.cls = int(d.number_or("cls", 0));
        det.dist_m = float(d.number_or("dist_m", -1.0));
        if (!std::isfinite(det.dist_m)) det.dist_m = -1;
        f.dets.push_back(det);
    }
    return f;
}

std::string detections_json(const DetFrame& f) {
    std::string o;
    char buf[256];
    std::snprintf(buf, sizeof buf, "{\"t_ns\":%lld,\"w\":%d,\"h\":%d,\"dets\":[", (long long)f.t_ns, f.w, f.h);
    o += buf;
    for (size_t i = 0; i < f.dets.size(); ++i) {
        const Det& d = f.dets[i];
        std::snprintf(buf, sizeof buf, "%s{\"box\":[%.1f,%.1f,%.1f,%.1f],\"score\":%.3f,\"cls\":%d",
                      i ? "," : "", d.box.x0, d.box.y0, d.box.x1, d.box.y1, d.score, d.cls);
        o += buf;
        if (d.dist_m >= 0) {
            std::snprintf(buf, sizeof buf, ",\"dist_m\":%.2f", d.dist_m);
            o += buf;
        }
        o += '}';
    }
    o += "]}";
    return o;
}

std::string objects_json(int64_t t_ns, int w, int h, const std::vector<Track>& tracks,
                         const std::vector<std::string>& labels) {
    std::string o;
    char buf[320];
    std::snprintf(buf, sizeof buf, "{\"t_ns\":%lld,\"w\":%d,\"h\":%d,\"objects\":[", (long long)t_ns, w, h);
    o += buf;
    const float fw = float(w > 0 ? w : 1), fh = float(h > 0 ? h : 1);
    bool first = true;
    for (const Track& t : tracks) {
        if (!first) o += ',';
        first = false;
        std::snprintf(buf, sizeof buf,
                      "{\"id\":%d,\"cls\":%d,\"label\":", t.id, t.cls);
        o += buf;
        o += json::escape(t.cls >= 0 && size_t(t.cls) < labels.size() ? labels[size_t(t.cls)]
                                                                     : std::to_string(t.cls));
        std::snprintf(buf, sizeof buf,
                      ",\"score\":%.3f,\"box\":[%.4f,%.4f,%.4f,%.4f],\"vx\":%.4f,\"vy\":%.4f,"
                      "\"coast\":%s",
                      t.score, t.box.x0 / fw, t.box.y0 / fh, t.box.x1 / fw, t.box.y1 / fh, t.vx / fw,
                      t.vy / fh, t.misses > 0 ? "true" : "false");
        o += buf;
        if (t.dist_m >= 0) {
            std::snprintf(buf, sizeof buf, ",\"dist_m\":%.2f", t.dist_m);
            o += buf;
        }
        o += '}';
    }
    o += "]}";
    return o;
}

}  // namespace jrt::vision
