#include <cmath>
#include <map>
#include <random>
#include <vector>

#include "jrt/json.hpp"
#include "jrt/vision/depth.hpp"
#include "jrt/vision/hungarian.hpp"
#include "jrt/vision/objects.hpp"
#include "jrt/vision/one_euro.hpp"
#include "jrt/vision/tracker.hpp"
#include "jrt/vision/yolo.hpp"
#include "jrt_test.hpp"

using namespace jrt::vision;

JRT_TEST(iou_and_nms_class_aware) {
    Box a{0, 0, 10, 10}, b{5, 0, 15, 10};
    CHECK_NEAR(iou(a, b), 50.0 / 150.0, 1e-6);
    CHECK_NEAR(iou(a, Box{20, 20, 30, 30}), 0, 0);
    std::vector<Det> d = {{a, 0.9f, 0}, {Box{1, 0, 11, 10}, 0.8f, 0}, {Box{1, 0, 11, 10}, 0.7f, 1}};
    nms(d, 0.5f, 10);
    CHECK_EQ(d.size(), size_t(2));  // same-class duplicate removed, other class kept
    CHECK_EQ(d[0].cls, 0);
    CHECK_EQ(d[1].cls, 1);
}

JRT_TEST(letterbox_roundtrip) {
    const Letterbox lb = Letterbox::fit(1920, 1080, 640, 640);
    CHECK_NEAR(lb.scale, 1.0 / 3.0, 1e-6);
    CHECK_NEAR(lb.pad_x, 0, 1e-4);
    CHECK_NEAR(lb.pad_y, 140, 1e-3);
    const Box net{100, 200, 300, 400};
    const Box src = lb.unmap(net);
    CHECK_NEAR(src.x0, 300, 1e-3);
    CHECK_NEAR(src.y0, 180, 1e-3);
    CHECK_NEAR(src.y1, 780, 1e-3);
}

JRT_TEST(yolo_decode_both_layouts) {
    const int nc = 3, n = 6, ch = 4 + nc;
    std::vector<float> cm(size_t(ch * n), 0.f);  // channel-major [ch][n]
    auto set = [&](int i, float cx, float cy, float w, float h, int cls, float s) {
        cm[size_t(0 * n + i)] = cx;
        cm[size_t(1 * n + i)] = cy;
        cm[size_t(2 * n + i)] = w;
        cm[size_t(3 * n + i)] = h;
        cm[size_t((4 + cls) * n + i)] = s;
    };
    set(0, 320, 320, 100, 100, 1, 0.9f);
    set(1, 322, 321, 100, 100, 1, 0.6f);  // duplicate of 0 -> suppressed
    set(2, 100, 200, 40, 80, 2, 0.8f);
    set(3, 500, 500, 50, 50, 0, 0.1f);    // below threshold
    set(4, 320, 320, 100, 100, 0, 0.7f);  // same place, other class -> kept
    const Letterbox lb = Letterbox::fit(1280, 720, 640, 640);
    YoloDecodeParams p;
    p.num_classes = nc;
    auto d = decode_yolo(cm.data(), n, YoloLayout::ChannelMajor, lb, p);
    CHECK_EQ(d.size(), size_t(3));
    if (d.size() == 3) {
        CHECK_EQ(d[0].cls, 1);
        CHECK_NEAR(d[0].box.cx(), 640, 0.5);
        CHECK_NEAR(d[0].box.w(), 200, 0.5);
    }
    std::vector<float> rm(size_t(ch * n));  // row-major [n][ch]
    for (int i = 0; i < n; ++i)
        for (int c = 0; c < ch; ++c) rm[size_t(i * ch + c)] = cm[size_t(c * n + i)];
    auto d2 = decode_yolo(rm.data(), n, YoloLayout::RowMajor, lb, p);
    CHECK_EQ(d2.size(), d.size());
}

JRT_TEST(hungarian_optimal_and_rectangular) {
    // Greedy row-by-row would take (0,0)=1 then (1,1)=10: total 11. Optimal is 2+3=5.
    std::vector<float> c = {1, 2, 3, 10};
    auto a = hungarian(c, 2, 2);
    CHECK_EQ(a[0], 1);
    CHECK_EQ(a[1], 0);
    auto r = hungarian({5, 1, 2, 8, 9, 3}, 3, 2);  // 3 rows, 2 cols
    int assigned = 0;
    for (int x : r) assigned += x >= 0;
    CHECK_EQ(assigned, 2);
    CHECK_EQ(r[0], 1);   // 1 + 2 = 3 is the optimum
    CHECK_EQ(r[1], 0);
    CHECK_EQ(r[2], -1);
}

JRT_TEST(one_euro_smooths_rest_and_follows_motion) {
    OneEuro f;
    f.min_cutoff = 1.0f;
    f.beta = 0.5f;
    std::mt19937 rng(1);
    std::normal_distribution<float> n(0, 0.2f);
    double raw_var = 0, filt_var = 0;
    for (int i = 0; i < 300; ++i) {
        const float z = 10.f + n(rng);
        const float y = f.filter(z, 1.f / 30.f);
        if (i > 30) {
            raw_var += (z - 10.) * (z - 10.);
            filt_var += (y - 10.) * (y - 10.);
        }
    }
    CHECK(filt_var < 0.2 * raw_var);
    OneEuro g;
    g.min_cutoff = 1.0f;
    g.beta = 0.5f;
    float y = 0;
    for (int i = 0; i < 60; ++i) y = g.filter(float(i), 1.f / 30.f);  // ramp at 30 units/s
    CHECK(std::fabs(y - 59.f) < 5.f);  // follows motion with bounded lag
}

JRT_TEST(object_depth_ignores_background) {
    const int W = 100, H = 100;
    std::vector<float> d(size_t(W * H), 12.0f);  // wall at 12 m
    for (int y = 30; y < 70; ++y)
        for (int x = 30; x < 70; ++x) d[size_t(y * W + x)] = 4.0f + 0.01f * float((x + y) % 5);
    d[size_t(50 * W + 50)] = 0.3f;  // flying pixel
    d[size_t(51 * W + 50)] = NAN;
    std::vector<float> scratch;
    const float z = object_depth(d.data(), W, H, 1.0f, 20, 20, 80, 80, scratch);
    CHECK_NEAR(z, 4.02, 0.05);  // the object, not the 12 m wall, not the outlier
    CHECK(std::isnan(object_depth(d.data(), W, H, 1.0f, 10, 10, 10, 10, scratch)));
}

namespace {
Det det(float cx, float cy, float w, float h, int cls = 0) { return {Box::from_cxcywh(cx, cy, w, h), 0.9f, cls}; }
}  // namespace

JRT_TEST(tracker_confirms_and_estimates_velocity) {
    Tracker t;
    std::vector<Track> out;
    for (int i = 0; i < 30; ++i) out = t.update({det(100 + 5.f * float(i), 200, 50, 80)}, 1.f / 30.f);
    CHECK_EQ(out.size(), size_t(1));
    if (out.empty()) return;
    CHECK_EQ(out[0].id, 1);
    CHECK_NEAR(out[0].vx, 150, 10);  // 5 px/frame at 30 fps
    CHECK_NEAR(out[0].vy, 0, 10);
    // not reported before min_hits
    Tracker t2;
    CHECK(t2.update({det(0, 0, 10, 10)}, 0.033f).empty());
    CHECK(t2.update({det(0, 0, 10, 10)}, 0.033f).empty());
    CHECK_EQ(t2.update({det(0, 0, 10, 10)}, 0.033f).size(), size_t(1));
}

JRT_TEST(tracker_keeps_ids_through_crossing) {
    Tracker t;
    std::map<int, float> start_x;
    std::vector<Track> out;
    for (int i = 0; i < 60; ++i) {
        const float xa = 100 + 8.f * float(i), xb = 580 - 8.f * float(i);  // they cross around i = 30
        out = t.update({det(xa, 200, 60, 120), det(xb, 230, 60, 120)}, 1.f / 30.f);
        if (i == 5)
            for (const Track& k : out) start_x[k.id] = k.box.cx();
    }
    CHECK_EQ(out.size(), size_t(2));
    for (const Track& k : out) {
        // The track that started on the left must now be moving right, and vice versa.
        CHECK(start_x.count(k.id));
        if (start_x[k.id] < 300) CHECK(k.vx > 0);
        else CHECK(k.vx < 0);
    }
}

JRT_TEST(tracker_coasts_then_deletes) {
    TrackerParams p;
    p.max_misses = 5;
    Tracker t(p);
    for (int i = 0; i < 10; ++i) t.update({det(100 + 4.f * float(i), 100, 40, 40)}, 1.f / 30.f);
    std::vector<Track> out;
    for (int i = 0; i < 3; ++i) out = t.update({}, 1.f / 30.f);  // occluded
    CHECK_EQ(out.size(), size_t(1));
    if (!out.empty()) {
        CHECK_EQ(out[0].misses, 3);
        CHECK_NEAR(out[0].box.cx(), 100 + 4.f * 12, 6);  // coasting on prediction
    }
    out = t.update({det(100 + 4.f * 13, 100, 40, 40)}, 1.f / 30.f);  // reappears
    CHECK_EQ(out.size(), size_t(1));
    if (!out.empty()) CHECK_EQ(out[0].id, 1);
    for (int i = 0; i < 6; ++i) out = t.update({}, 1.f / 30.f);
    CHECK(out.empty());
}

JRT_TEST(tracker_class_aware) {
    Tracker t;
    for (int i = 0; i < 5; ++i) t.update({det(100, 100, 40, 40, 0)}, 0.033f);
    auto out = t.update({det(100, 100, 40, 40, 2)}, 0.033f);  // other class, same spot
    CHECK_EQ(out.size(), size_t(1));
    if (!out.empty()) {
        CHECK_EQ(out[0].cls, 0);
        CHECK_EQ(out[0].misses, 1);
    }
}

JRT_TEST(objects_json_roundtrip) {
    const char* in = R"({"t_ns":5,"w":1000,"h":500,"dets":[{"box":[100,50,200,250],"score":0.8,"cls":2,"dist_m":7.5}]})";
    auto f = parse_detections(in);
    CHECK(f.has_value());
    if (!f) return;
    CHECK_EQ(f->dets.size(), size_t(1));
    CHECK_EQ(f->dets[0].cls, 2);
    CHECK_NEAR(f->dets[0].dist_m, 7.5, 1e-6);
    auto again = parse_detections(detections_json(*f));
    CHECK(again && again->dets.size() == 1);
    CHECK(!parse_detections(R"({"w":10,"h":10,"dets":[{"box":[5,5,1,1]}]})"));  // inverted box
    CHECK(!parse_detections(R"({"w":0,"h":10,"dets":[]})"));
    CHECK(!parse_detections("not json"));

    Track tr;
    tr.id = 3;
    tr.cls = 2;
    tr.score = 0.8f;
    tr.box = {100, 50, 200, 250};
    tr.vx = 100;
    tr.dist_m = 7.5f;
    const std::string js = objects_json(5, 1000, 500, {tr}, {"person", "bicycle", "car"});
    auto v = jrt::json::parse(js);
    CHECK(v.has_value());
    if (!v) return;
    const auto& o = v->get("objects")->arr.at(0);
    CHECK_EQ(o.get("label")->str, std::string("car"));
    CHECK_NEAR(o.get("box")->arr[0].num, 0.1, 1e-4);
    CHECK_NEAR(o.get("box")->arr[3].num, 0.5, 1e-4);
    CHECK_NEAR(o.get("vx")->num, 0.1, 1e-4);
}
