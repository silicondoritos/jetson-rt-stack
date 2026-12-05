#include "jrt/fmp4.hpp"

#include <cstring>

#include "jrt/bytes.hpp"

namespace jrt::fmp4 {
namespace {

// Appends big-endian fields; Box backpatches its own size on close.
class Writer {
   public:
    explicit Writer(Bytes& b) : b_(b) {}
    void u8(uint32_t v) { b_.push_back(uint8_t(v)); }
    void u16(uint32_t v) {
        u8(v >> 8);
        u8(v);
    }
    void u24(uint32_t v) {
        u8(v >> 16);
        u16(v & 0xFFFF);
    }
    void u32(uint32_t v) {
        u16(v >> 16);
        u16(v & 0xFFFF);
    }
    void u64(uint64_t v) {
        u32(uint32_t(v >> 32));
        u32(uint32_t(v));
    }
    void zeros(size_t n) { b_.insert(b_.end(), n, 0); }
    void bytes(const uint8_t* p, size_t n) { b_.insert(b_.end(), p, p + n); }
    void type(const char (&t)[5]) { bytes(reinterpret_cast<const uint8_t*>(t), 4); }
    size_t pos() const { return b_.size(); }
    Bytes& buf() { return b_; }

   private:
    Bytes& b_;
};

class Box {
   public:
    Box(Writer& w, const char (&t)[5]) : w_(w), start_(w.pos()) {
        w_.u32(0);
        w_.type(t);
    }
    Box(Writer& w, const char (&t)[5], uint8_t version, uint32_t flags) : Box(w, t) {
        w_.u8(version);
        w_.u24(flags);
    }
    ~Box() { put_u32(w_.buf().data() + start_, uint32_t(w_.pos() - start_)); }
    Box(const Box&) = delete;
    Box& operator=(const Box&) = delete;

   private:
    Writer& w_;
    size_t start_;
};

constexpr uint32_t kMatrix[9] = {0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000};

void matrix(Writer& w) {
    for (uint32_t v : kMatrix) w.u32(v);
}

void write_avcc(Writer& w, const VideoConfig& c) {
    Box avcc(w, "avcC");
    w.u8(1);              // configurationVersion
    w.u8(c.sps[1]);       // AVCProfileIndication
    w.u8(c.sps[2]);       // profile_compatibility (constraint flags)
    w.u8(c.sps[3]);       // AVCLevelIndication
    w.u8(0xFC | 3);       // lengthSizeMinusOne = 3: 4-byte NAL lengths
    w.u8(0xE0 | 1);       // numOfSequenceParameterSets
    w.u16(uint32_t(c.sps.size()));
    w.bytes(c.sps.data(), c.sps.size());
    w.u8(1);  // numOfPictureParameterSets
    w.u16(uint32_t(c.pps.size()));
    w.bytes(c.pps.data(), c.pps.size());
    const int p = c.sps_info.profile_idc;
    if (p == 100 || p == 110 || p == 122 || p == 144) {  // ISO/IEC 14496-15 5.3.3.1.2
        w.u8(0xFC | uint32_t(c.sps_info.chroma_format_idc & 3));
        w.u8(0xF8 | uint32_t((c.sps_info.bit_depth_luma - 8) & 7));
        w.u8(0xF8 | uint32_t((c.sps_info.bit_depth_chroma - 8) & 7));
        w.u8(0);  // numOfSequenceParameterSetExt
    }
}

}  // namespace

std::optional<VideoConfig> config_from_annexb(const uint8_t* au, size_t n) {
    VideoConfig c;
    for (const h264::Nal& nal : h264::split(au, n)) {
        if (nal.type == h264::kSps && c.sps.empty()) c.sps.assign(au + nal.off, au + nal.off + nal.len);
        if (nal.type == h264::kPps && c.pps.empty()) c.pps.assign(au + nal.off, au + nal.off + nal.len);
    }
    if (c.sps.size() < 4 || c.pps.empty() || c.sps.size() > 0xFFFF || c.pps.size() > 0xFFFF) return std::nullopt;
    auto info = h264::parse_sps(c.sps.data(), c.sps.size());
    if (!info) return std::nullopt;
    c.sps_info = *info;
    c.width = info->width;
    c.height = info->height;
    c.codec = h264::codec_string(c.sps.data(), c.sps.size());
    return c;
}

Bytes init_segment(const VideoConfig& c) {
    Bytes b;
    b.reserve(768);
    Writer w(b);
    {
        Box ftyp(w, "ftyp");
        w.type("iso6");  // major brand
        w.u32(0);        // minor version
        w.type("iso6");
        w.type("cmfc");  // CMAF track file
        w.type("avc1");
        w.type("mp41");
        w.type("dash");
    }
    Box moov(w, "moov");
    {
        Box mvhd(w, "mvhd", 0, 0);
        w.u32(0);  // creation_time
        w.u32(0);  // modification_time
        w.u32(1000);
        w.u32(0);  // duration: unknown (fragmented)
        w.u32(0x00010000);  // rate 1.0
        w.u16(0x0100);      // volume 1.0
        w.zeros(10);
        matrix(w);
        w.zeros(24);  // pre_defined
        w.u32(2);     // next_track_ID
    }
    {
        Box trak(w, "trak");
        {
            Box tkhd(w, "tkhd", 0, 0x000003);  // enabled | in_movie
            w.u32(0);
            w.u32(0);
            w.u32(1);  // track_ID
            w.u32(0);
            w.u32(0);  // duration
            w.zeros(8);
            w.u16(0);  // layer
            w.u16(0);  // alternate_group
            w.u16(0);  // volume (video)
            w.u16(0);
            matrix(w);
            w.u32(uint32_t(c.width) << 16);
            w.u32(uint32_t(c.height) << 16);
        }
        Box mdia(w, "mdia");
        {
            Box mdhd(w, "mdhd", 0, 0);
            w.u32(0);
            w.u32(0);
            w.u32(kTimescale);
            w.u32(0);
            w.u16(0x55C4);  // language "und"
            w.u16(0);
        }
        {
            Box hdlr(w, "hdlr", 0, 0);
            w.u32(0);
            w.type("vide");
            w.zeros(12);
            static const char name[] = "jrt video";
            w.bytes(reinterpret_cast<const uint8_t*>(name), sizeof name);  // NUL-terminated
        }
        Box minf(w, "minf");
        {
            Box vmhd(w, "vmhd", 0, 1);
            w.zeros(8);  // graphicsmode + opcolor
        }
        {
            Box dinf(w, "dinf");
            Box dref(w, "dref", 0, 0);
            w.u32(1);
            Box url(w, "url ", 0, 1);  // self-contained
        }
        Box stbl(w, "stbl");
        {
            Box stsd(w, "stsd", 0, 0);
            w.u32(1);
            Box avc1(w, "avc1");
            w.zeros(6);  // reserved
            w.u16(1);    // data_reference_index
            w.zeros(16); // pre_defined + reserved
            w.u16(uint32_t(c.width));
            w.u16(uint32_t(c.height));
            w.u32(0x00480000);  // 72 dpi
            w.u32(0x00480000);
            w.u32(0);
            w.u16(1);  // frame_count
            w.zeros(32);  // compressorname
            w.u16(0x0018);  // depth
            w.u16(0xFFFF);  // pre_defined = -1
            write_avcc(w, c);
        }
        for (const char* t : {"stts", "stsc", "stco"}) {  // empty full boxes: samples live in fragments
            w.u32(16);
            w.bytes(reinterpret_cast<const uint8_t*>(t), 4);
            w.u32(0);  // version + flags
            w.u32(0);  // entry_count
        }
        {
            Box stsz(w, "stsz", 0, 0);
            w.u32(0);
            w.u32(0);
        }
    }
    {
        Box mvex(w, "mvex");
        Box trex(w, "trex", 0, 0);
        w.u32(1);  // track_ID
        w.u32(1);  // default_sample_description_index
        w.u32(0);
        w.u32(0);
        w.u32(0);
    }
    return b;
}

Bytes avcc_from_annexb(const uint8_t* au, size_t n) {
    Bytes out;
    out.reserve(n + 16);
    for (const h264::Nal& nal : h264::split(au, n)) {
        if (nal.type == h264::kSps || nal.type == h264::kPps || nal.type == h264::kAud) continue;
        uint8_t len[4];
        put_u32(len, uint32_t(nal.len));
        out.insert(out.end(), len, len + 4);
        out.insert(out.end(), au + nal.off, au + nal.off + nal.len);
    }
    return out;
}

Bytes fragment(const FragmentInfo& info, std::span<const Sample> samples) {
    size_t payload = 0;
    for (const Sample& s : samples) payload += s.data ? s.data->size() : 0;
    Bytes b;
    b.reserve(payload + 128 + samples.size() * 12);
    Writer w(b);
    if (info.capture_wall_ms > 0) {
        Box prft(w, "prft", 1, 0);  // flags 0: wall clock at encoder input (capture)
        w.u32(1);                   // reference_track_ID
        w.u64(ntp_from_unix_ms(info.capture_wall_ms));
        w.u64(info.base_dts);  // media_time (version 1: 64-bit)
    }
    const size_t moof_start = w.pos();
    size_t data_offset_pos = 0;
    {
        Box moof(w, "moof");
        {
            Box mfhd(w, "mfhd", 0, 0);
            w.u32(info.sequence);
        }
        Box traf(w, "traf");
        {
            Box tfhd(w, "tfhd", 0, 0x020000);  // default-base-is-moof
            w.u32(1);
        }
        {
            Box tfdt(w, "tfdt", 1, 0);
            w.u64(info.base_dts);
        }
        {
            // data-offset | sample-duration | sample-size | sample-flags
            Box trun(w, "trun", 0, 0x000001 | 0x000100 | 0x000200 | 0x000400);
            w.u32(uint32_t(samples.size()));
            data_offset_pos = w.pos();
            w.u32(0);  // patched below
            for (const Sample& s : samples) {
                w.u32(s.duration);
                w.u32(uint32_t(s.data ? s.data->size() : 0));
                // sync: depends_on=2 (no other picture); else depends_on=1 + is_non_sync_sample
                w.u32(s.key ? 0x02000000u : 0x01010000u);
            }
        }
    }
    const size_t moof_size = w.pos() - moof_start;
    put_u32(b.data() + data_offset_pos, uint32_t(moof_size + 8));  // first sample, from the moof's start
    w.u32(uint32_t(8 + payload));
    w.type("mdat");
    for (const Sample& s : samples)
        if (s.data) w.bytes(s.data->data(), s.data->size());
    return b;
}

std::vector<BoxRef> boxes(const uint8_t* p, size_t n) {
    std::vector<BoxRef> out;
    size_t off = 0;
    while (off + 8 <= n) {
        uint64_t size = get_u32(p + off);
        size_t header = 8;
        if (size == 1) {
            if (off + 16 > n) break;
            size = get_u64(p + off + 8);
            header = 16;
        } else if (size == 0) {
            size = n - off;
        }
        if (size < header || size > n - off) break;
        out.push_back({get_u32(p + off + 4), off, size_t(size), header});
        off += size_t(size);
    }
    return out;
}

std::string fourcc_str(uint32_t t) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) {
        const char ch = char((t >> (24 - 8 * i)) & 0xFF);
        s[size_t(i)] = (ch >= 32 && ch < 127) ? ch : '?';
    }
    return s;
}

uint64_t ntp_from_unix_ms(int64_t ms) {
    constexpr uint64_t kNtpUnixOffset = 2'208'988'800ull;  // 1900-01-01 to 1970-01-01, seconds
    const uint64_t sec = (uint64_t(ms / 1000) + kNtpUnixOffset) & 0xFFFFFFFFull;  // wraps per era
    const uint64_t frac = (uint64_t(ms % 1000) << 32) / 1000;
    return (sec << 32) | frac;
}

int64_t unix_ms_from_ntp(uint64_t ntp) {
    constexpr uint64_t kNtpUnixOffset = 2'208'988'800ull;
    // NTP seconds wrap in February 2036 (era 1); a value below the 1970 offset
    // can only be from era 1, since nothing here predates 1970.
    uint64_t ntp_sec = ntp >> 32;
    if (ntp_sec < kNtpUnixOffset) ntp_sec += 1ull << 32;
    const uint64_t sec = ntp_sec - kNtpUnixOffset;
    const uint64_t ms = ((ntp & 0xFFFFFFFFull) * 1000 + (1ull << 31)) >> 32;
    return int64_t(sec * 1000 + ms);
}

}  // namespace jrt::fmp4
