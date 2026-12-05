// =============================================================================
// jrt/webrtc_crypto.hpp   DTLS-SRTP for the WebRTC egress (needs OpenSSL >= 3)
// =============================================================================
// The only part of the toolkit with a third-party dependency, and an optional
// one: without OpenSSL at build time crypto_available() is false, the relay
// answers WHEP with 501 and everything else is unchanged.
//
//   Srtp         SRTP_AES128_CM_HMAC_SHA1_80 (RFC 3711), the profile every
//                WebRTC implementation must support: AES-128 counter mode for
//                the payload, HMAC-SHA1 truncated to 80 bits over the packet
//                and the rollover counter. One object per direction.
//   DtlsContext  the relay's self-signed ECDSA P-256 certificate, made at
//                start; its SHA-256 fingerprint goes into every SDP answer.
//   DtlsSession  one handshake as the DTLS server, datagrams in and out (no
//                socket inside). When it completes, the peer's certificate
//                must match the fingerprint from its SDP offer, and the SRTP
//                master keys are exported (RFC 5764).
// =============================================================================
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jrt/webrtc.hpp"

namespace jrt::rtc {

bool crypto_available();

class Srtp {
   public:
    Srtp(std::span<const uint8_t> master_key, std::span<const uint8_t> master_salt);  // 16 + 14 bytes
    ~Srtp();
    Srtp(const Srtp&) = delete;
    Srtp& operator=(const Srtp&) = delete;

    // In place: encrypt the payload, append the 10-byte tag. Packets must be given in sequence order.
    bool protect_rtp(Bytes& pkt);
    // The receiving side, for tests and tools: authenticate, decrypt, strip the tag. No replay window.
    bool unprotect_rtp(Bytes& pkt);
    // In place: encrypt after the first 8 bytes, append E|index and the tag.
    bool protect_rtcp(Bytes& pkt);
    // In place: authenticate, decrypt, strip the trailer. False if the tag is wrong or it is a replay.
    bool unprotect_rtcp(Bytes& pkt);

    struct SessionKeys {
        std::array<uint8_t, 16> rtp_key{}, rtcp_key{};
        std::array<uint8_t, 14> rtp_salt{}, rtcp_salt{};
        std::array<uint8_t, 20> rtp_auth{}, rtcp_auth{};
    };
    const SessionKeys& keys() const;  // derived keys, for the RFC 3711 B.3 vectors

   private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

class DtlsContext {
   public:
    static std::unique_ptr<DtlsContext> create(std::string& err);
    ~DtlsContext();
    const std::string& fingerprint() const { return fingerprint_; }  // "AB:CD:..." sha-256
    void* native() const { return ctx_; }

   private:
    DtlsContext() = default;
    void* ctx_ = nullptr;
    std::string fingerprint_;
};

class DtlsSession {
   public:
    enum class State { Handshaking, Ready, Failed };
    explicit DtlsSession(const DtlsContext& ctx, bool client = false);  // client: for tests (the browser's side)
    ~DtlsSession();
    DtlsSession(const DtlsSession&) = delete;
    DtlsSession& operator=(const DtlsSession&) = delete;

    void start(std::vector<Bytes>& out);                                // client only: first flight
    void feed(const uint8_t* p, size_t n, std::vector<Bytes>& out);     // one received datagram
    void on_timer(std::vector<Bytes>& out);                             // retransmit a lost flight
    State state() const { return state_; }
    const std::string& error() const { return error_; }
    std::string peer_fingerprint() const;                               // after Ready
    // Master key + salt per direction (RFC 5764 s4.2). False before Ready.
    bool export_keys(std::array<uint8_t, 30>& client, std::array<uint8_t, 30>& server) const;

   private:
    void step(std::vector<Bytes>& out);
    struct Impl;
    std::unique_ptr<Impl> d_;
    State state_ = State::Handshaking;
    std::string error_;
};

}  // namespace jrt::rtc
