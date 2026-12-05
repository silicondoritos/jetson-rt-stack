#!/usr/bin/env bash
# =============================================================================
# scripts/webrtc_check.sh BUILD_DIR   WebRTC egress, from outside (CTest: webrtc)
# =============================================================================
# The unit tests run ICE, DTLS, SRTP and loss repair against the hub in one
# process. This checks what they cannot:
#   - WHEP over the relay's real HTTP server: 201 + SDP answer + Location for an
#     offer, 400 with a reason for a useless one, DELETE, CORS preflight, the
#     token (Bearer header, as WHEP clients send it), /api/webrtc, --webrtc off
#   - SRTP against another implementation: the packet the unit test protected is
#     rebuilt here with the openssl CLI (AES-128-CTR) and Python's hmac, from the
#     master key, following RFC 3711. Same bytes, or the browser would not decode.
# Exit 77 (= skipped) without curl/python3, or when the relay has no OpenSSL.
# =============================================================================
set -u
B=${1:?usage: webrtc_check.sh BUILD_DIR}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if ! command -v curl >/dev/null || ! command -v python3 >/dev/null; then echo "SKIP: curl or python3 not found"; exit 77; fi
T=$(mktemp -d); PIDS=()
cleanup() { for p in ${PIDS[@]+"${PIDS[@]}"}; do kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$T"/*.log; do echo "--- $f"; tail -8 "$f"; done; exit 1; }
ok() { echo "  ok   $*"; }
H=http://127.0.0.1:19180

"$B/jrt-relay" --ingest 127.0.0.1:19100 --sub 127.0.0.1:19101 --http 127.0.0.1:19180 --webrtc 127.0.0.1:19189 \
  --token sesame --web "$ROOT/web" --log-every 60 >"$T/relay.log" 2>&1 & PIDS+=($!)
for _ in $(seq 50); do curl -s -o /dev/null "$H/time" && break; sleep 0.1; done
grep -q "webrtc off: built without OpenSSL" "$T/relay.log" && { echo "SKIP: built without OpenSSL"; exit 77; }
grep -q "listening webrtc udp 127.0.0.1:19189" "$T/relay.log" || fail "the relay did not open its WebRTC port"

# A browser's recvonly offer, reduced to what matters.
FP=$(python3 -c 'print(":".join(["AB"]*32))')
printf '%s\r\n' 'v=0' 'o=- 1 2 IN IP4 127.0.0.1' 's=-' 't=0 0' 'a=group:BUNDLE 0' \
  'm=video 9 UDP/TLS/RTP/SAVPF 96 106' 'c=IN IP4 0.0.0.0' 'a=ice-ufrag:test' 'a=ice-pwd:0123456789abcdefghijklmn' \
  "a=fingerprint:sha-256 $FP" 'a=setup:actpass' 'a=mid:0' \
  'a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay' 'a=recvonly' 'a=rtcp-mux' \
  'a=rtpmap:96 VP8/90000' 'a=rtpmap:106 H264/90000' 'a=rtcp-fb:106 nack' 'a=rtcp-fb:106 nack pli' \
  'a=fmtp:106 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f' >"$T/offer.sdp"
post() { curl -s -o "$T/answer.sdp" -D "$T/head.txt" -w '%{http_code}' -X POST -H 'Content-Type: application/sdp' "$@" \
  --data-binary @"$T/offer.sdp" "$H/whep/cam1"; }

[ "$(post)" = 403 ] || fail "an offer without the token was not refused"
[ "$(post -H 'Authorization: Bearer wrong')" = 403 ] || fail "a wrong token was not refused"
[ "$(post -H 'Authorization: Bearer sesame')" = 201 ] || fail "POST /whep/cam1 did not answer 201: $(cat "$T/answer.sdp")"
ok "token: refused without it, accepted as a Bearer header"
tr -d '\r' <"$T/answer.sdp" >"$T/a.txt"
for want in 'a=ice-lite' 'm=video 9 UDP/TLS/RTP/SAVPF 106' 'a=setup:passive' 'a=sendonly' 'a=rtcp-mux' \
            'a=candidate:1 1 udp 2130706431 127.0.0.1 19189 typ host' 'a=end-of-candidates' \
            'a=extmap:5 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay'; do
  grep -qxF "$want" "$T/a.txt" || fail "the answer lacks '$want'"
done
grep -Eq '^a=fingerprint:sha-256 ([0-9A-F]{2}:){31}[0-9A-F]{2}$' "$T/a.txt" || fail "no certificate fingerprint in the answer"
LOC=$(tr -d '\r' <"$T/head.txt" | sed -n 's/^[Ll]ocation: //p')
case "$LOC" in /whep/cam1/?*) ;; *) fail "no Location for the session: '$LOC'";; esac
grep -qi '^content-type: application/sdp' "$T/head.txt" || fail "the answer is not application/sdp"
ok "201 with an ICE-lite, send-only H.264 answer (host candidate on the UDP port) and a Location"

N=$(curl -s "$H/api/webrtc?t=sesame" | python3 -c 'import json,sys; j=json.load(sys.stdin); print(len(j["sessions"]), j["sessions"][0]["connected"])')
[ "$N" = "1 False" ] || fail "/api/webrtc does not list the session as pending: $N"
printf 'v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:0\r\n' >"$T/offer.sdp"
[ "$(post -H 'Authorization: Bearer sesame')" = 400 ] || fail "an offer without video was not refused"
grep -q "no H.264 video" "$T/answer.sdp" || fail "the refusal does not say why"
ok "an offer without H.264 video: 400, with the reason"

del() { curl -s -o /dev/null -w '%{http_code}' -X DELETE -H 'Authorization: Bearer sesame' "$H$LOC"; }
[ "$(del)" = 200 ] || fail "DELETE of the session failed"
[ "$(del)" = 404 ] || fail "a second DELETE did not answer 404"
[ "$(curl -s "$H/api/webrtc?t=sesame" | python3 -c 'import json,sys; print(len(json.load(sys.stdin)["sessions"]))')" = 0 ] ||
  fail "the session is still listed after DELETE"
curl -s -D - -o /dev/null -X OPTIONS -H 'Origin: http://example.test' "$H/whep/cam1" | tr -d '\r' >"$T/pre.txt"
grep -q '^HTTP/1.1 204' "$T/pre.txt" || fail "no CORS preflight answer"
grep -qi '^access-control-allow-methods:.*DELETE' "$T/pre.txt" || fail "the preflight does not allow DELETE"
ok "DELETE ends the session (then 404); CORS preflight answered"

"$B/jrt-relay" --ingest 127.0.0.1:19102 --sub 127.0.0.1:19103 --http 127.0.0.1:19181 --webrtc off --log-every 60 \
  >"$T/relay_off.log" 2>&1 & PIDS+=($!)
for _ in $(seq 50); do curl -s -o /dev/null http://127.0.0.1:19181/time && break; sleep 0.1; done
C=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-binary 'v=0' http://127.0.0.1:19181/whep/cam1)
[ "$C" = 501 ] || fail "--webrtc off: expected 501, got $C"
ok "--webrtc off: 501"

if command -v openssl >/dev/null; then
  JRT_SRTP_DUMP="$T/srtp.txt" "$B/jrt_tests" rtc_srtp_protect >"$T/unit.log" 2>&1 || fail "the SRTP unit test failed"
  python3 - "$T/srtp.txt" <<'PY' || fail "SRTP differs from the openssl + hmac reference"
import hashlib, hmac, subprocess, sys
key, salt, plain, ours = (bytes.fromhex(x) for x in open(sys.argv[1]).read().split())
def ctr(k, iv, n):  # AES-128-CTR keystream, by another implementation
    return subprocess.run(["openssl", "enc", "-aes-128-ctr", "-K", k.hex(), "-iv", iv.hex(), "-nosalt"],
                          input=bytes(n), capture_output=True, check=True).stdout
def derive(label, n):  # RFC 3711 s4.3.1, key derivation rate 0
    iv = bytearray(salt + b"\0\0"); iv[7] ^= label
    return ctr(key, bytes(iv), n)
k_e, k_a, k_s = derive(0, 16), derive(1, 20), derive(2, 14)
hdr = 12 + 4 * (plain[0] & 15)
if plain[0] & 0x10: hdr += 4 + 4 * int.from_bytes(plain[hdr + 2:hdr + 4], "big")
roc = bytes(4)
iv = bytearray(k_s + b"\0\0")
for i in range(4): iv[4 + i] ^= plain[8 + i]          # SSRC
for i, b in enumerate(roc + plain[2:4]): iv[8 + i] ^= b  # index = ROC || SEQ
body = bytes(a ^ b for a, b in zip(plain[hdr:], ctr(k_e, bytes(iv), len(plain) - hdr)))
ref = plain[:hdr] + body
ref += hmac.new(k_a, ref + roc, hashlib.sha1).digest()[:10]
sys.exit(0 if ref == ours else 1)
PY
  ok "SRTP packet identical to one built with the openssl CLI and Python hmac (RFC 3711)"
else
  echo "  skip SRTP cross-check: no openssl command"
fi
echo "PASS"
