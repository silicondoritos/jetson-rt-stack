#include "jrt/h264.hpp"

#include <algorithm>
#include <cstdio>

#include "jrt/bitreader.hpp"

namespace jrt::h264 {
namespace {

// Index of the next 00 00 01 at or after `from`, or npos.
size_t find_start(const uint8_t* p, size_t n, size_t from) {
    for (size_t i = from; i + 2 < n; ++i) {
        if (p[i + 2] > 1) {  // fast skip: a start code cannot end here
            i += 2;
            continue;
        }
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    }
    return size_t(-1);
}

size_t strip_trailing_zeros(const uint8_t* p, size_t begin, size_t end) {
    while (end > begin && p[end - 1] == 0) --end;
    return end;
}

constexpr uint8_t kStart4[4] = {0, 0, 0, 1};

}  // namespace

std::vector<Nal> split(const uint8_t* p, size_t n) {
    std::vector<Nal> out;
    size_t sc = find_start(p, n, 0);
    while (sc != size_t(-1)) {
        const size_t begin = sc + 3;
        const size_t next = find_start(p, n, begin);
        const size_t end = strip_trailing_zeros(p, begin, next == size_t(-1) ? n : next);
        if (end > begin) out.push_back({begin, end - begin, nal_type(p[begin])});
        sc = next;
    }
    return out;
}

void note_nal(AuInfo& info, uint8_t header) {
    const int t = nal_type(header);
    ++info.nals;
    if (t == kIdr) info.idr = info.vcl = true;
    else if (t == kSlice) info.vcl = true;
    else if (t == kSps) info.sps = true;
    else if (t == kPps) info.pps = true;
}

AuInfo classify(const uint8_t* p, size_t n) {
    AuInfo info;
    for (const Nal& nal : split(p, n)) note_nal(info, p[nal.off]);
    return info;
}

bool starts_new_au(const uint8_t* nal, size_t n, bool au_has_vcl) {
    if (!au_has_vcl || n == 0) return false;
    const int t = nal_type(nal[0]);
    if (t == kAud || t == kSps || t == kPps || t == kSei || (t >= 14 && t <= 18)) return true;
    if (t == kSlice || t == kIdr) {
        // first_mb_in_slice is ue(v); the value 0 is the single bit '1'.
        return n >= 2 && (nal[1] & 0x80) != 0;
    }
    return false;
}

std::string codec_string(const uint8_t* sps, size_t n) {
    if (n < 4 || nal_type(sps[0]) != kSps) return {};
    char buf[16];
    std::snprintf(buf, sizeof buf, "avc1.%02X%02X%02X", sps[1], sps[2], sps[3]);
    return buf;
}

std::string codec_string_from_au(const uint8_t* p, size_t n) {
    for (const Nal& nal : split(p, n))
        if (nal.type == kSps) return codec_string(p + nal.off, nal.len);
    return {};
}

namespace {
void skip_scaling_list(BitReader& br, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; ++j) {
        if (next != 0) next = (last + br.se() + 256) % 256;
        last = next == 0 ? last : next;
    }
}
}  // namespace

std::optional<SpsInfo> parse_sps(const uint8_t* nal, size_t n) {
    if (n < 4 || nal_type(nal[0]) != kSps) return std::nullopt;
    const std::vector<uint8_t> rbsp = unescape_rbsp(nal + 1, n - 1);
    BitReader br(rbsp.data(), rbsp.size());
    SpsInfo s;
    s.profile_idc = int(br.bits(8));
    s.constraint_flags = uint8_t(br.bits(8));
    s.level_idc = int(br.bits(8));
    if (br.ue() > 31) return std::nullopt;  // seq_parameter_set_id
    switch (s.profile_idc) {
        case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138:
        case 139: case 134: case 135: {
            s.chroma_format_idc = int(br.ue());
            if (s.chroma_format_idc > 3) return std::nullopt;
            if (s.chroma_format_idc == 3) br.bit();  // separate_colour_plane_flag
            s.bit_depth_luma = 8 + int(br.ue());
            s.bit_depth_chroma = 8 + int(br.ue());
            br.bit();             // qpprime_y_zero_transform_bypass_flag
            if (br.bit()) {       // seq_scaling_matrix_present_flag
                const int lists = s.chroma_format_idc != 3 ? 8 : 12;
                for (int i = 0; i < lists; ++i)
                    if (br.bit()) skip_scaling_list(br, i < 6 ? 16 : 64);
            }
            break;
        }
        default: break;
    }
    br.ue();  // log2_max_frame_num_minus4
    const uint32_t poc_type = br.ue();
    if (poc_type == 0) {
        br.ue();  // log2_max_pic_order_cnt_lsb_minus4
    } else if (poc_type == 1) {
        br.bit();
        br.se();
        br.se();
        const uint32_t cycle = br.ue();
        if (cycle > 255) return std::nullopt;
        for (uint32_t i = 0; i < cycle; ++i) br.se();
    } else if (poc_type != 2) {
        return std::nullopt;
    }
    br.ue();  // max_num_ref_frames
    br.bit();  // gaps_in_frame_num_value_allowed_flag
    const uint32_t w_mbs = br.ue() + 1, h_units = br.ue() + 1;
    const uint32_t frame_mbs_only = br.bit();
    if (!frame_mbs_only) br.bit();  // mb_adaptive_frame_field_flag
    br.bit();                       // direct_8x8_inference_flag
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (br.bit()) {  // frame_cropping_flag
        cl = br.ue();
        cr = br.ue();
        ct = br.ue();
        cb = br.ue();
    }
    if (br.overrun || w_mbs > 1024 || h_units > 1024) return std::nullopt;
    // Crop units (Table 6-1): luma samples per chroma sample, doubled vertically for field coding.
    const uint32_t sub_w = (s.chroma_format_idc == 1 || s.chroma_format_idc == 2) ? 2 : 1;
    const uint32_t sub_h = s.chroma_format_idc == 1 ? 2 : 1;
    const uint32_t unit_x = s.chroma_format_idc == 0 ? 1 : sub_w;
    const uint32_t unit_y = (s.chroma_format_idc == 0 ? 1 : sub_h) * (2 - frame_mbs_only);
    const int64_t w = int64_t(w_mbs) * 16 - int64_t(unit_x) * (cl + cr);
    const int64_t h = int64_t(h_units) * 16 * (2 - frame_mbs_only) - int64_t(unit_y) * (ct + cb);
    if (w <= 0 || h <= 0) return std::nullopt;
    s.width = int(w);
    s.height = int(h);
    if (br.bit()) {  // vui_parameters_present_flag: only as far as timing_info
        if (br.bit()) {  // aspect_ratio_info_present_flag
            if (br.bits(8) == 255) br.skip(32);  // Extended_SAR
        }
        if (br.bit()) br.bit();  // overscan_info_present -> overscan_appropriate
        if (br.bit()) {          // video_signal_type_present_flag
            br.skip(4);
            if (br.bit()) br.skip(24);  // colour_description_present_flag
        }
        if (br.bit()) {  // chroma_loc_info_present_flag
            br.ue();
            br.ue();
        }
        if (br.bit()) {  // timing_info_present_flag
            s.num_units_in_tick = br.bits(32);
            s.time_scale = br.bits(32);
        }
        if (br.overrun) s.num_units_in_tick = s.time_scale = 0;
    }
    return s;
}

void AuAssembler::feed(const uint8_t* p, size_t n) {
    buf_.insert(buf_.end(), p, p + n);
    for (;;) {
        if (nal_begin_ < 0) {
            const size_t sc = find_start(buf_.data(), buf_.size(), 0);
            if (sc == size_t(-1)) {  // garbage before the first start code: keep 2 bytes
                if (buf_.size() > 2) buf_.erase(buf_.begin(), buf_.end() - 2);
                return;
            }
            buf_.erase(buf_.begin(), buf_.begin() + long(sc));
            nal_begin_ = 3;
            scan_ = 3;
        }
        const size_t next = find_start(buf_.data(), buf_.size(), scan_);
        if (next == size_t(-1)) {
            // A start code may straddle feeds: resume two bytes back next time.
            scan_ = buf_.size() >= 2 ? std::max<size_t>(size_t(nal_begin_), buf_.size() - 2)
                                     : size_t(nal_begin_);
            return;
        }
        const size_t end = strip_trailing_zeros(buf_.data(), size_t(nal_begin_), next);
        if (end > size_t(nal_begin_)) on_nal(buf_.data() + nal_begin_, end - size_t(nal_begin_));
        buf_.erase(buf_.begin(), buf_.begin() + long(next));
        nal_begin_ = 3;
        scan_ = 3;
    }
}

void AuAssembler::flush() {
    if (nal_begin_ >= 0 && buf_.size() > size_t(nal_begin_)) {
        const size_t end = strip_trailing_zeros(buf_.data(), size_t(nal_begin_), buf_.size());
        if (end > size_t(nal_begin_)) on_nal(buf_.data() + nal_begin_, end - size_t(nal_begin_));
    }
    buf_.clear();
    nal_begin_ = -1;
    scan_ = 0;
    emit();
}

void AuAssembler::on_nal(const uint8_t* p, size_t n) {
    if (starts_new_au(p, n, info_.vcl)) emit();
    au_.insert(au_.end(), kStart4, kStart4 + 4);
    au_.insert(au_.end(), p, p + n);
    note_nal(info_, p[0]);
}

void AuAssembler::emit() {
    if (au_.empty()) return;
    std::vector<uint8_t> au;
    au.swap(au_);
    const AuInfo info = info_;
    info_ = AuInfo{};
    sink_(std::move(au), info);
}

}  // namespace jrt::h264
