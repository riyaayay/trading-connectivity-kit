#include "gateway/fix_codec.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace kit {
namespace {

constexpr char kSOH = '\x01';
constexpr std::size_t kMaxFrameSize = 65536;
constexpr std::size_t kTrailerLen = 7; // "10=ddd\x01"
constexpr const char* kSync = "8=FIX";
constexpr std::size_t kSyncLen = 5;
constexpr const char* kBeginField = "8=FIX.4.4\x01";
constexpr std::size_t kBeginFieldLen = 10;

bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_trailer_at(const std::string& s, std::size_t pos) {
    if (pos + kTrailerLen > s.size()) return false;
    return s[pos] == '1' && s[pos + 1] == '0' && s[pos + 2] == '=' &&
           is_ascii_digit(s[pos + 3]) && is_ascii_digit(s[pos + 4]) &&
           is_ascii_digit(s[pos + 5]) && s[pos + 6] == kSOH;
}

std::string compute_checksum_str(const std::string& data, std::size_t len) {
    unsigned int sum = 0;
    for (std::size_t i = 0; i < len; ++i) {
        sum += static_cast<unsigned char>(data[i]);
    }
    char buf[4];
    std::snprintf(buf, sizeof(buf), "%03u", sum & 0xFFu);
    return std::string(buf, 3);
}

// Finds a complete "10=ddd<SOH>8=FIX" (preceded by SOH or at start) starting at >= from
// and with the trailer starting strictly before limit_trailer_pos.
std::size_t find_early_trailer_before_fix(const std::string& buf,
                                          std::size_t from,
                                          std::size_t limit_trailer_pos) {
    const std::size_t max_pos = std::min(limit_trailer_pos, buf.size());
    std::size_t pos = from;
    while (pos + kTrailerLen + kSyncLen <= buf.size() && pos < max_pos) {
        const std::size_t t = buf.find("10=", pos);
        if (t == std::string::npos || t >= max_pos) return std::string::npos;
        if ((t == from || buf[t - 1] == kSOH) &&
            is_trailer_at(buf, t) &&
            t + kTrailerLen + kSyncLen <= buf.size() &&
            buf.compare(t + kTrailerLen, kSyncLen, kSync) == 0) {
            return t;
        }
        pos = t + 1;
    }
    return std::string::npos;
}

// Finds the end (exclusive) of a bad frame starting at 0, looking for the first
// trailer "10=ddd<SOH>" before any next "8=FIX", or else the next "8=FIX".
// Sets found_trailer to true and trailer_pos if a trailer was located.
std::size_t find_bad_frame_end(const std::string& buf,
                               std::size_t search_from,
                               bool* found_trailer,
                               std::size_t* trailer_pos) {
    if (found_trailer) *found_trailer = false;
    if (trailer_pos) *trailer_pos = std::string::npos;

    const std::size_t next_fix = buf.find(kSync, search_from);
    const std::size_t bound = (next_fix == std::string::npos) ? buf.size() : next_fix;

    std::size_t pos = search_from;
    while (pos + kTrailerLen <= bound) {
        const std::size_t t = buf.find("10=", pos);
        if (t == std::string::npos || t + kTrailerLen > bound) break;
        if ((t == search_from || buf[t - 1] == kSOH) && is_trailer_at(buf, t)) {
            if (found_trailer) *found_trailer = true;
            if (trailer_pos) *trailer_pos = t;
            return t + kTrailerLen;
        }
        pos = t + 1;
    }

    return next_fix; // npos if neither trailer nor next 8=FIX found
}

bool parse_tag_number(const std::string& s, std::size_t start, std::size_t len, int* out) {
    if (len == 0 || len > 9) return false;
    int val = 0;
    for (std::size_t i = 0; i < len; ++i) {
        const char c = s[start + i];
        if (!is_ascii_digit(c)) return false;
        val = val * 10 + (c - '0');
    }
    if (val <= 0) return false;
    *out = val;
    return true;
}

bool parse_fields(const std::string& raw, Fields* fields, std::string* bad_token) {
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t soh = raw.find(kSOH, pos);
        if (soh == std::string::npos) {
            if (bad_token) *bad_token = raw.substr(pos);
            return false;
        }
        const std::size_t eq = raw.find('=', pos);
        if (eq == std::string::npos || eq >= soh) {
            if (bad_token) *bad_token = raw.substr(pos, soh - pos);
            return false;
        }
        int tag = 0;
        if (!parse_tag_number(raw, pos, eq - pos, &tag)) {
            if (bad_token) *bad_token = raw.substr(pos, soh - pos);
            return false;
        }
        fields->emplace_back(tag, raw.substr(eq + 1, soh - (eq + 1)));
        pos = soh + 1;
    }
    return true;
}

// Length of the longest suffix of buf that is a strict prefix of "8=FIX".
std::size_t partial_sync_suffix(const std::string& buf) {
    const std::size_t max_k = std::min<std::size_t>(kSyncLen - 1, buf.size());
    for (std::size_t k = max_k; k > 0; --k) {
        if (buf.compare(buf.size() - k, k, kSync, k) == 0) {
            return k;
        }
    }
    return 0;
}

} // namespace

struct Decoder::Impl {
    std::string buf;

    void emit_garbled(Decoded& out,
                      std::string reason,
                      std::string declared,
                      std::string computed,
                      std::size_t consume_len) {
        out.garbled.push_back(Garbled{
            std::move(reason),
            std::move(declared),
            std::move(computed),
            buf.substr(0, consume_len),
        });
        buf.erase(0, consume_len);
    }

    bool resync_and_emit(Decoded& out,
                         const std::string& reason,
                         const std::string& declared,
                         const std::string& computed,
                         std::size_t search_from,
                         bool force_flush) {
        bool found_trailer = false;
        std::size_t tpos = std::string::npos;
        const std::size_t end = find_bad_frame_end(buf, search_from, &found_trailer, &tpos);
        if (end != std::string::npos) {
            emit_garbled(out, reason, declared, computed, end);
            return true;
        }
        if (force_flush || buf.size() > kMaxFrameSize) {
            emit_garbled(out, reason, declared, computed, buf.size());
            return true;
        }
        return false; // wait for trailer or next 8=FIX
    }

    Decoded feed(const char* data, std::size_t n) {
        Decoded out;
        if (data != nullptr && n > 0) {
            buf.append(data, n);
        }

        while (!buf.empty()) {
            // 1. Sync to "8=FIX".
            if (buf.size() < kSyncLen) {
                if (std::string(kSync, buf.size()) == buf) {
                    break; // wait for more bytes
                }
                const std::size_t keep = partial_sync_suffix(buf);
                emit_garbled(out, "header", kSync, buf.substr(0, buf.size() - keep),
                             buf.size() - keep);
                break;
            }

            if (buf.compare(0, kSyncLen, kSync) != 0) {
                const std::size_t next = buf.find(kSync, 1);
                if (next != std::string::npos) {
                    emit_garbled(out, "header", kSync, buf.substr(0, std::min<std::size_t>(next, kSyncLen)),
                                 next);
                    continue;
                }
                const std::size_t keep = partial_sync_suffix(buf);
                const std::size_t drop = buf.size() - keep;
                emit_garbled(out, "header", kSync, buf.substr(0, std::min<std::size_t>(drop, kSyncLen)),
                             drop);
                break;
            }

            // 2. Validate first tag: "8=FIX.4.4<SOH>".
            if (buf.size() < kBeginFieldLen) {
                if (std::string(kBeginField, buf.size()) == buf) {
                    break; // wait for more bytes
                }
                if (!resync_and_emit(out, "header", "FIX.4.4", buf, kSyncLen, false)) {
                    break;
                }
                continue;
            }
            if (buf.compare(0, kBeginFieldLen, kBeginField) != 0) {
                const std::size_t soh = buf.find(kSOH, 2);
                const std::string got = (soh != std::string::npos && soh < 32)
                                            ? buf.substr(2, soh - 2)
                                            : buf.substr(0, std::min<std::size_t>(buf.size(), 16));
                if (!resync_and_emit(out, "header", "FIX.4.4", got, kSyncLen, false)) {
                    break;
                }
                continue;
            }

            // 3. Validate second tag: "9=<digits><SOH>".
            const std::size_t pos9 = kBeginFieldLen;
            if (buf.size() < pos9 + 2) {
                if (buf.size() == pos9 + 1 && buf[pos9] != '9') {
                    if (!resync_and_emit(out, "header", "9=", buf.substr(pos9, 1), pos9, false)) {
                        break;
                    }
                    continue;
                }
                break; // wait for more bytes
            }
            if (buf[pos9] != '9' || buf[pos9 + 1] != '=') {
                if (!resync_and_emit(out, "header", "9=", buf.substr(pos9, 2), pos9, false)) {
                    break;
                }
                continue;
            }

            const std::size_t len_start = pos9 + 2;
            const std::size_t soh9 = buf.find(kSOH, len_start);
            if (soh9 == std::string::npos) {
                // Validate digits received so far so garbage doesn't stall.
                bool bad = false;
                for (std::size_t i = len_start; i < buf.size(); ++i) {
                    if (!is_ascii_digit(buf[i])) {
                        bad = true;
                        break;
                    }
                }
                if (bad || (buf.size() - len_start) > 6) {
                    if (!resync_and_emit(out, "body_length", buf.substr(len_start), "", len_start, false)) {
                        break;
                    }
                    continue;
                }
                break; // wait for more bytes
            }

            const std::size_t len_digits = soh9 - len_start;
            const std::string declared_len_str = buf.substr(len_start, len_digits);
            std::size_t body_len = 0;
            bool len_ok = (len_digits > 0 && len_digits <= 9);
            for (char c : declared_len_str) {
                if (!is_ascii_digit(c)) {
                    len_ok = false;
                    break;
                }
                body_len = body_len * 10 + static_cast<std::size_t>(c - '0');
            }
            if (!len_ok) {
                if (!resync_and_emit(out, "body_length", declared_len_str, "", len_start, false)) {
                    break;
                }
                continue;
            }

            const std::size_t body_start = soh9 + 1;

            // 4. Detect BodyLength too long: complete "10=ddd<SOH>8=FIX" before claimed end.
            const bool exceeds_cap = (body_len > kMaxFrameSize) ||
                                     (body_start + body_len > kMaxFrameSize) ||
                                     (body_start + body_len + kTrailerLen > kMaxFrameSize);
            const std::size_t claimed_trailer_pos = exceeds_cap
                                                        ? kMaxFrameSize
                                                        : (body_start + body_len);
            const std::size_t early_t = find_early_trailer_before_fix(buf, body_start,
                                                                      claimed_trailer_pos);
            if (early_t != std::string::npos) {
                const std::string computed_len = std::to_string(early_t - body_start);
                emit_garbled(out, "body_length", declared_len_str, computed_len,
                             early_t + kTrailerLen);
                continue;
            }

            // 5. Enforce 64 KiB frame cap.
            if (exceeds_cap) {
                resync_and_emit(out, "body_length", declared_len_str, "max_65536",
                                body_start, true);
                continue;
            }

            const std::size_t claimed_frame_len = body_start + body_len + kTrailerLen;

            // 6. Validate third tag: must start with "35=".
            if (body_len < 3) {
                if (buf.size() < claimed_frame_len) {
                    break;
                }
                resync_and_emit(out, "header", "35=", buf.substr(body_start, body_len),
                                body_start, true);
                continue;
            }
            if (buf.size() < body_start + 3) {
                break; // wait for more bytes
            }
            if (buf.compare(body_start, 3, "35=") != 0) {
                if (!resync_and_emit(out, "header", "35=", buf.substr(body_start, 3),
                                     body_start, buf.size() >= claimed_frame_len)) {
                    break;
                }
                continue;
            }

            // 7. Wait until full claimed frame has arrived.
            if (buf.size() < claimed_frame_len) {
                break;
            }

            // 8. Validate trailer at claimed position (catches BodyLength too short/wrong).
            const std::size_t trailer_pos = body_start + body_len;
            if (buf[trailer_pos - 1] != kSOH || !is_trailer_at(buf, trailer_pos)) {
                bool found_trailer = false;
                std::size_t actual_t = std::string::npos;
                const std::size_t end = find_bad_frame_end(buf, body_start, &found_trailer, &actual_t);
                const std::string computed_len = (found_trailer && actual_t != std::string::npos)
                                                     ? std::to_string(actual_t - body_start)
                                                     : "";
                const std::size_t consume = (end != std::string::npos) ? end : buf.size();
                emit_garbled(out, "body_length", declared_len_str, computed_len, consume);
                continue;
            }

            // 9. Validate checksum.
            const std::string declared_csum = buf.substr(trailer_pos + 3, 3);
            const std::string computed_csum = compute_checksum_str(buf, trailer_pos);
            if (declared_csum != computed_csum) {
                emit_garbled(out, "checksum", declared_csum, computed_csum, claimed_frame_len);
                continue;
            }

            // 10. Parse fields and emit complete message.
            std::string raw = buf.substr(0, claimed_frame_len);
            Fields fields;
            std::string bad_token;
            if (!parse_fields(raw, &fields, &bad_token)) {
                emit_garbled(out, "header", "tag=value", bad_token, claimed_frame_len);
                continue;
            }
            buf.erase(0, claimed_frame_len);
            out.messages.push_back(Message{std::move(fields), std::move(raw)});
        }

        return out;
    }
};

Decoder::Decoder() : p_(std::make_unique<Impl>()) {}
Decoder::~Decoder() = default;

Decoded Decoder::feed(const char* data, std::size_t n) {
    return p_->feed(data, n);
}

std::string encode(const Fields& body) {
    std::string body_str;
    for (const auto& kv : body) {
        body_str += std::to_string(kv.first);
        body_str.push_back('=');
        body_str += kv.second;
        body_str.push_back(kSOH);
    }

    std::string frame;
    frame.reserve(kBeginFieldLen + 12 + body_str.size() + kTrailerLen);
    frame += kBeginField;
    frame += "9=";
    frame += std::to_string(body_str.size());
    frame.push_back(kSOH);
    frame += body_str;

    const std::string csum = compute_checksum_str(frame, frame.size());
    frame += "10=";
    frame += csum;
    frame.push_back(kSOH);
    return frame;
}

std::string retransmit(const std::string& raw, const std::string& sending_time) {
    Fields orig;
    if (!parse_fields(raw, &orig, nullptr) || orig.empty()) {
        return "";
    }

    std::string orig_sending_time;
    std::string existing_orig_sending_time;
    for (const auto& kv : orig) {
        if (kv.first == 52 && orig_sending_time.empty()) {
            orig_sending_time = kv.second;
        } else if (kv.first == 122 && existing_orig_sending_time.empty()) {
            existing_orig_sending_time = kv.second;
        }
    }
    const std::string& tag122 = !existing_orig_sending_time.empty()
                                    ? existing_orig_sending_time
                                    : orig_sending_time;

    Fields out_body;
    out_body.reserve(orig.size() + 2);
    bool emitted_52_and_dup = false;
    for (const auto& kv : orig) {
        if (kv.first == 8 || kv.first == 9 || kv.first == 10 ||
            kv.first == 43 || kv.first == 122) {
            continue;
        }
        if (kv.first == 52) {
            out_body.emplace_back(52, sending_time);
            out_body.emplace_back(43, "Y");
            if (!tag122.empty()) {
                out_body.emplace_back(122, tag122);
            }
            emitted_52_and_dup = true;
        } else {
            out_body.push_back(kv);
        }
    }
    if (!emitted_52_and_dup) {
        out_body.emplace_back(43, "Y");
        out_body.emplace_back(52, sending_time);
        if (!tag122.empty()) {
            out_body.emplace_back(122, tag122);
        }
    }
    return encode(out_body);
}

} // namespace kit
