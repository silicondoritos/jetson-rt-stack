#include "jrt/webrtc_crypto.hpp"

#include <cstdio>
#include <cstring>

#include "jrt/bytes.hpp"

#if defined(JRT_HAVE_OPENSSL)
#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

namespace jrt::rtc {

#if !defined(JRT_HAVE_OPENSSL)

bool crypto_available() { return false; }
struct Srtp::Impl {
    SessionKeys keys;
};
Srtp::Srtp(std::span<const uint8_t>, std::span<const uint8_t>) : d_(std::make_unique<Impl>()) {}
Srtp::~Srtp() = default;
bool Srtp::protect_rtp(Bytes&) { return false; }
bool Srtp::unprotect_rtp(Bytes&) { return false; }
bool Srtp::protect_rtcp(Bytes&) { return false; }
bool Srtp::unprotect_rtcp(Bytes&) { return false; }
const Srtp::SessionKeys& Srtp::keys() const { return d_->keys; }
std::unique_ptr<DtlsContext> DtlsContext::create(std::string& err) {
    err = "built without OpenSSL";
    return nullptr;
}
DtlsContext::~DtlsContext() = default;
struct DtlsSession::Impl {};
DtlsSession::DtlsSession(const DtlsContext&, bool) : state_(State::Failed), error_("built without OpenSSL") {}
DtlsSession::~DtlsSession() = default;
void DtlsSession::start(std::vector<Bytes>&) {}
void DtlsSession::feed(const uint8_t*, size_t, std::vector<Bytes>&) {}
void DtlsSession::on_timer(std::vector<Bytes>&) {}
void DtlsSession::step(std::vector<Bytes>&) {}
std::string DtlsSession::peer_fingerprint() const { return {}; }
bool DtlsSession::export_keys(std::array<uint8_t, 30>&, std::array<uint8_t, 30>&) const { return false; }

#else

bool crypto_available() { return true; }

// --- SRTP (RFC 3711) ---------------------------------------------------------------------

namespace {

constexpr size_t kTag = 10;

// keystream XOR data, AES-128 counter mode with a full 16-byte initial counter block.
bool aes_ctr(EVP_CIPHER_CTX* c, const uint8_t* key, const uint8_t iv[16], uint8_t* data, size_t n) {
    int out = 0;
    if (EVP_EncryptInit_ex(c, key ? EVP_aes_128_ctr() : nullptr, nullptr, key, iv) != 1) return false;
    return n == 0 || EVP_EncryptUpdate(c, data, &out, data, int(n)) == 1;
}

}  // namespace

struct Srtp::Impl {
    SessionKeys keys;
    EVP_CIPHER_CTX* rtp = nullptr;
    EVP_CIPHER_CTX* rtcp = nullptr;
    EVP_MAC* mac = nullptr;
    EVP_MAC_CTX* rtp_mac = nullptr;
    EVP_MAC_CTX* rtcp_mac = nullptr;
    bool ok = false;
    uint32_t roc = 0;
    int32_t last_seq = -1;
    uint32_t rtcp_index = 0;
    uint32_t rtcp_seen = 0;  // highest SRTCP index accepted
    bool rtcp_any = false;

    bool tag(EVP_MAC_CTX* m, const uint8_t* a, size_t an, const uint8_t* b, size_t bn, uint8_t out[kTag]) {
        uint8_t full[20];
        size_t len = 0;
        if (EVP_MAC_init(m, nullptr, 0, nullptr) != 1 || EVP_MAC_update(m, a, an) != 1 ||
            EVP_MAC_update(m, b, bn) != 1 || EVP_MAC_final(m, full, &len, sizeof full) != 1 || len != 20)
            return false;
        std::memcpy(out, full, kTag);
        return true;
    }
};

Srtp::Srtp(std::span<const uint8_t> master_key, std::span<const uint8_t> master_salt) : d_(std::make_unique<Impl>()) {
    if (master_key.size() != 16 || master_salt.size() != 14) return;
    EVP_CIPHER_CTX* kdf = EVP_CIPHER_CTX_new();
    // RFC 3711 s4.3.1 with key_derivation_rate 0: x = salt XOR (label at byte 7); keystream of AES-CM(x * 2^16).
    auto derive = [&](uint8_t label, uint8_t* out, size_t n) {
        uint8_t iv[16] = {0};
        std::memcpy(iv, master_salt.data(), 14);
        iv[7] ^= label;
        std::memset(out, 0, n);
        return aes_ctr(kdf, master_key.data(), iv, out, n);
    };
    SessionKeys& k = d_->keys;
    bool ok = kdf && derive(0, k.rtp_key.data(), 16) && derive(1, k.rtp_auth.data(), 20) &&
              derive(2, k.rtp_salt.data(), 14) && derive(3, k.rtcp_key.data(), 16) &&
              derive(4, k.rtcp_auth.data(), 20) && derive(5, k.rtcp_salt.data(), 14);
    EVP_CIPHER_CTX_free(kdf);
    d_->rtp = EVP_CIPHER_CTX_new();
    d_->rtcp = EVP_CIPHER_CTX_new();
    d_->mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
    if (!ok || !d_->rtp || !d_->rtcp || !d_->mac) return;
    const uint8_t zero[16] = {0};
    ok = aes_ctr(d_->rtp, k.rtp_key.data(), zero, nullptr, 0) && aes_ctr(d_->rtcp, k.rtcp_key.data(), zero, nullptr, 0);
    char sha1[] = "SHA1";
    const OSSL_PARAM params[] = {OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, sha1, 0),
                                 OSSL_PARAM_construct_end()};
    d_->rtp_mac = EVP_MAC_CTX_new(d_->mac);
    d_->rtcp_mac = EVP_MAC_CTX_new(d_->mac);
    ok = ok && d_->rtp_mac && d_->rtcp_mac && EVP_MAC_init(d_->rtp_mac, k.rtp_auth.data(), 20, params) == 1 &&
         EVP_MAC_init(d_->rtcp_mac, k.rtcp_auth.data(), 20, params) == 1;
    d_->ok = ok;
}

Srtp::~Srtp() {
    EVP_MAC_CTX_free(d_->rtp_mac);
    EVP_MAC_CTX_free(d_->rtcp_mac);
    EVP_MAC_free(d_->mac);
    EVP_CIPHER_CTX_free(d_->rtp);
    EVP_CIPHER_CTX_free(d_->rtcp);
}

const Srtp::SessionKeys& Srtp::keys() const { return d_->keys; }

bool Srtp::protect_rtp(Bytes& pkt) {
    if (!d_->ok || pkt.size() < 12) return false;
    size_t hdr = 12 + 4 * size_t(pkt[0] & 0x0f);
    if (pkt[0] & 0x10) {
        if (pkt.size() < hdr + 4) return false;
        hdr += 4 + 4 * size_t(get_u16(&pkt[hdr + 2]));
    }
    if (pkt.size() < hdr) return false;
    const uint16_t seq = get_u16(&pkt[2]);
    if (d_->last_seq >= 0 && seq < uint16_t(d_->last_seq) && uint16_t(d_->last_seq) - seq > 0x8000) ++d_->roc;
    d_->last_seq = seq;
    // IV = (salt * 2^16) XOR (SSRC * 2^64) XOR (index * 2^16), index = ROC || SEQ
    uint8_t iv[16] = {0};
    std::memcpy(iv, d_->keys.rtp_salt.data(), 14);
    for (int i = 0; i < 4; ++i) iv[4 + i] ^= pkt[8 + size_t(i)];
    uint8_t idx[6];
    put_u32(idx, d_->roc);
    put_u16(idx + 4, seq);
    for (int i = 0; i < 6; ++i) iv[8 + i] ^= idx[i];
    if (!aes_ctr(d_->rtp, nullptr, iv, pkt.data() + hdr, pkt.size() - hdr)) return false;
    uint8_t roc[4], t[kTag];
    put_u32(roc, d_->roc);
    if (!d_->tag(d_->rtp_mac, pkt.data(), pkt.size(), roc, 4, t)) return false;
    pkt.insert(pkt.end(), t, t + kTag);
    return true;
}

bool Srtp::unprotect_rtp(Bytes& pkt) {
    if (!d_->ok || pkt.size() < 12 + kTag) return false;
    const size_t body = pkt.size() - kTag;
    size_t hdr = 12 + 4 * size_t(pkt[0] & 0x0f);
    if (pkt[0] & 0x10) {
        if (body < hdr + 4) return false;
        hdr += 4 + 4 * size_t(get_u16(&pkt[hdr + 2]));
    }
    if (body < hdr) return false;
    // RFC 3711 s3.3.1: the rollover counter this sequence number most likely belongs to.
    const uint16_t seq = get_u16(&pkt[2]);
    uint32_t v = d_->roc;
    if (d_->last_seq >= 0) {
        const int s_l = d_->last_seq;
        if (s_l < 32768) v = (int(seq) - s_l > 32768) ? d_->roc - 1 : d_->roc;
        else v = (s_l - 32768 > int(seq)) ? d_->roc + 1 : d_->roc;
    }
    uint8_t roc[4], t[kTag];
    put_u32(roc, v);
    if (!d_->tag(d_->rtp_mac, pkt.data(), body, roc, 4, t)) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < kTag; ++i) diff |= uint8_t(t[i] ^ pkt[body + i]);
    if (diff) return false;
    pkt.resize(body);
    uint8_t iv[16] = {0};
    std::memcpy(iv, d_->keys.rtp_salt.data(), 14);
    for (int i = 0; i < 4; ++i) iv[4 + i] ^= pkt[8 + size_t(i)];
    uint8_t idx[6];
    put_u32(idx, v);
    put_u16(idx + 4, seq);
    for (int i = 0; i < 6; ++i) iv[8 + i] ^= idx[i];
    if (!aes_ctr(d_->rtp, nullptr, iv, pkt.data() + hdr, pkt.size() - hdr)) return false;
    if (d_->last_seq < 0 || v > d_->roc || (v == d_->roc && int(seq) > d_->last_seq)) {
        d_->roc = v;
        d_->last_seq = seq;
    }
    return true;
}

bool Srtp::protect_rtcp(Bytes& pkt) {
    if (!d_->ok || pkt.size() < 8) return false;
    const uint32_t index = (d_->rtcp_index++) & 0x7fffffff;
    uint8_t iv[16] = {0};
    std::memcpy(iv, d_->keys.rtcp_salt.data(), 14);
    for (int i = 0; i < 4; ++i) iv[4 + i] ^= pkt[4 + size_t(i)];
    uint8_t idx[6] = {0, 0};
    put_u32(idx + 2, index);
    for (int i = 0; i < 6; ++i) iv[8 + i] ^= idx[i];
    if (!aes_ctr(d_->rtcp, nullptr, iv, pkt.data() + 8, pkt.size() - 8)) return false;
    uint8_t trailer[4], t[kTag];
    put_u32(trailer, index | 0x80000000u);  // E = 1: encrypted
    pkt.insert(pkt.end(), trailer, trailer + 4);
    if (!d_->tag(d_->rtcp_mac, pkt.data(), pkt.size(), nullptr, 0, t)) return false;
    pkt.insert(pkt.end(), t, t + kTag);
    return true;
}

bool Srtp::unprotect_rtcp(Bytes& pkt) {
    if (!d_->ok || pkt.size() < 8 + 4 + kTag) return false;
    const size_t body = pkt.size() - kTag;
    uint8_t t[kTag];
    if (!d_->tag(d_->rtcp_mac, pkt.data(), body, nullptr, 0, t)) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < kTag; ++i) diff |= uint8_t(t[i] ^ pkt[body + i]);
    if (diff) return false;
    const uint32_t word = get_u32(&pkt[body - 4]);
    const uint32_t index = word & 0x7fffffff;
    if (d_->rtcp_any && index <= d_->rtcp_seen) return false;  // replayed or reordered: feedback is not worth a window
    d_->rtcp_any = true;
    d_->rtcp_seen = index;
    pkt.resize(body - 4);
    if (word & 0x80000000u) {
        uint8_t iv[16] = {0};
        std::memcpy(iv, d_->keys.rtcp_salt.data(), 14);
        for (int i = 0; i < 4; ++i) iv[4 + i] ^= pkt[4 + size_t(i)];
        uint8_t idx[6] = {0, 0};
        put_u32(idx + 2, index);
        for (int i = 0; i < 6; ++i) iv[8 + i] ^= idx[i];
        if (!aes_ctr(d_->rtcp, nullptr, iv, pkt.data() + 8, pkt.size() - 8)) return false;
    }
    return true;
}

// --- DTLS ---------------------------------------------------------------------------------

namespace {

std::string hex_fingerprint(X509* x) {
    uint8_t md[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    if (!x || X509_digest(x, EVP_sha256(), md, &n) != 1) return {};
    std::string s;
    char b[4];
    for (unsigned i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, i ? ":%02X" : "%02X", md[i]);
        s += b;
    }
    return s;
}

std::string last_error() {
    char buf[200] = "unknown";
    const unsigned long e = ERR_get_error();
    if (e) ERR_error_string_n(e, buf, sizeof buf);
    ERR_clear_error();
    return buf;
}

// The write side of the session: every BIO_write is one DTLS datagram. A memory BIO would glue a
// whole flight into one buffer and lose the boundaries the MTU-sized records were built for.
int dgram_write(BIO* b, const char* p, int n) {
    auto* q = static_cast<std::vector<Bytes>*>(BIO_get_data(b));
    if (!q || n <= 0) return n;
    q->emplace_back(reinterpret_cast<const uint8_t*>(p), reinterpret_cast<const uint8_t*>(p) + n);
    return n;
}
long dgram_ctrl(BIO*, int cmd, long, void*) {
    switch (cmd) {
        case BIO_CTRL_FLUSH: return 1;
        case BIO_CTRL_DGRAM_QUERY_MTU: return 1200;
        default: return 0;
    }
}
int dgram_create(BIO* b) {
    BIO_set_init(b, 1);
    return 1;
}
BIO_METHOD* dgram_method() {
    static BIO_METHOD* m = [] {
        BIO_METHOD* x = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "jrt datagram queue");
        BIO_meth_set_write(x, dgram_write);
        BIO_meth_set_ctrl(x, dgram_ctrl);
        BIO_meth_set_create(x, dgram_create);
        return x;
    }();
    return m;
}

int accept_any_cert(int, X509_STORE_CTX*) { return 1; }  // identity is the SDP fingerprint, checked after the handshake

}  // namespace

std::unique_ptr<DtlsContext> DtlsContext::create(std::string& err) {
    std::unique_ptr<DtlsContext> c(new DtlsContext());
    SSL_CTX* ctx = SSL_CTX_new(DTLS_method());
    const char* curve = "P-256";
    EVP_PKEY* key = EVP_EC_gen(curve);
    X509* x = X509_new();
    bool ok = ctx && key && x;
    if (ok) {
        X509_set_version(x, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
        X509_gmtime_adj(X509_getm_notBefore(x), -86400);
        X509_gmtime_adj(X509_getm_notAfter(x), 365L * 86400);
        X509_set_pubkey(x, key);
        X509_NAME* name = X509_NAME_new();
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("jrt-relay"), -1, -1, 0);
        X509_set_subject_name(x, name);
        X509_set_issuer_name(x, name);
        X509_NAME_free(name);
        ok = X509_sign(x, key, EVP_sha256()) > 0 && SSL_CTX_use_certificate(ctx, x) == 1 &&
             SSL_CTX_use_PrivateKey(ctx, key) == 1 && SSL_CTX_check_private_key(ctx) == 1 &&
             SSL_CTX_set_min_proto_version(ctx, DTLS1_2_VERSION) == 1 &&
             SSL_CTX_set_tlsext_use_srtp(ctx, "SRTP_AES128_CM_SHA1_80") == 0;  // 0 is success for this one call
    }
    if (ok) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, accept_any_cert);
        SSL_CTX_set_options(ctx, SSL_OP_NO_QUERY_MTU);
        c->fingerprint_ = hex_fingerprint(x);
        ok = !c->fingerprint_.empty();
    }
    if (!ok) err = "DTLS setup: " + last_error();
    X509_free(x);
    EVP_PKEY_free(key);
    if (!ok) {
        SSL_CTX_free(ctx);
        return nullptr;
    }
    c->ctx_ = ctx;
    return c;
}

DtlsContext::~DtlsContext() { SSL_CTX_free(static_cast<SSL_CTX*>(ctx_)); }

struct DtlsSession::Impl {
    SSL* ssl = nullptr;
    BIO* rbio = nullptr;
    std::vector<Bytes> out;  // datagrams written by OpenSSL since the last drain
};

DtlsSession::DtlsSession(const DtlsContext& ctx, bool client) : d_(std::make_unique<Impl>()) {
    d_->ssl = SSL_new(static_cast<SSL_CTX*>(ctx.native()));
    d_->rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(dgram_method());
    if (!d_->ssl || !d_->rbio || !wbio) {
        state_ = State::Failed;
        error_ = "DTLS session: " + last_error();
        BIO_free(wbio);
        BIO_free(d_->rbio);
        d_->rbio = nullptr;
        return;
    }
    BIO_set_mem_eof_return(d_->rbio, -1);  // an empty buffer means "wait", not "end of stream"
    BIO_set_data(wbio, &d_->out);
    SSL_set_bio(d_->ssl, d_->rbio, wbio);  // the SSL owns both from here
    SSL_set_mtu(d_->ssl, 1200);
    if (client) SSL_set_connect_state(d_->ssl);
    else SSL_set_accept_state(d_->ssl);
}

DtlsSession::~DtlsSession() {
    if (d_->ssl) SSL_free(d_->ssl);
    else if (d_->rbio) BIO_free(d_->rbio);
}

void DtlsSession::step(std::vector<Bytes>& out) {
    if (state_ == State::Handshaking) {
        const int rc = SSL_do_handshake(d_->ssl);
        if (rc == 1) {
            state_ = State::Ready;
        } else {
            const int e = SSL_get_error(d_->ssl, rc);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
                state_ = State::Failed;
                error_ = "DTLS handshake: " + last_error();
            }
        }
    } else if (state_ == State::Ready) {
        uint8_t buf[2048];  // nothing rides on DTLS but alerts; reading keeps the state machine fed
        const int rc = SSL_read(d_->ssl, buf, sizeof buf);
        if (rc <= 0) {
            const int e = SSL_get_error(d_->ssl, rc);
            if (e == SSL_ERROR_ZERO_RETURN) {
                state_ = State::Failed;
                error_ = "peer closed the DTLS session";
            }
        }
    }
    ERR_clear_error();
    for (auto& d : d_->out) out.push_back(std::move(d));
    d_->out.clear();
}

void DtlsSession::start(std::vector<Bytes>& out) {
    if (state_ == State::Handshaking) step(out);
}

void DtlsSession::feed(const uint8_t* p, size_t n, std::vector<Bytes>& out) {
    if (state_ == State::Failed || !d_->ssl) return;
    BIO_write(d_->rbio, p, int(n));
    step(out);
}

void DtlsSession::on_timer(std::vector<Bytes>& out) {
    if (state_ != State::Handshaking || !d_->ssl) return;
    if (DTLSv1_handle_timeout(d_->ssl) < 0) {
        state_ = State::Failed;
        error_ = "DTLS handshake timed out";
    }
    for (auto& d : d_->out) out.push_back(std::move(d));
    d_->out.clear();
}

std::string DtlsSession::peer_fingerprint() const {
    if (state_ != State::Ready) return {};
    X509* x = SSL_get1_peer_certificate(d_->ssl);
    std::string f = hex_fingerprint(x);
    X509_free(x);
    return f;
}

bool DtlsSession::export_keys(std::array<uint8_t, 30>& client, std::array<uint8_t, 30>& server) const {
    if (state_ != State::Ready) return false;
    static const char label[] = "EXTRACTOR-dtls_srtp";
    uint8_t m[60];  // client key, server key, client salt, server salt (RFC 5764 s4.2)
    if (SSL_export_keying_material(d_->ssl, m, sizeof m, label, sizeof label - 1, nullptr, 0, 0) != 1) return false;
    std::memcpy(client.data(), m, 16);
    std::memcpy(server.data(), m + 16, 16);
    std::memcpy(client.data() + 16, m + 32, 14);
    std::memcpy(server.data() + 16, m + 46, 14);
    return true;
}

#endif  // JRT_HAVE_OPENSSL

}  // namespace jrt::rtc
