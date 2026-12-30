#include "journal.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace kit {
namespace {

constexpr std::size_t kHeaderSize = 24;
constexpr std::size_t kTrailerSize = 4;
constexpr std::uint32_t kMaxPayloadLen = 65536;

// Standard IEEE 802.3 CRC-32 (matches zlib.crc32).
std::uint32_t crc32_ieee(const std::uint8_t* data, std::size_t len) {
    static std::uint32_t table[256];
    static bool initialized = false;
    if (!initialized) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                if (c & 1u) c = 0xEDB88320u ^ (c >> 1);
                else c >>= 1;
            }
            table[i] = c;
        }
        initialized = true;
    }
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::uint32_t read_u32_le(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t read_u64_le(const std::uint8_t* p) {
    return static_cast<std::uint64_t>(read_u32_le(p)) |
           (static_cast<std::uint64_t>(read_u32_le(p + 4)) << 32);
}

void write_u32_le(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

void write_u64_le(std::uint8_t* p, std::uint64_t v) {
    write_u32_le(p, static_cast<std::uint32_t>(v & 0xFFFFFFFFu));
    write_u32_le(p + 4, static_cast<std::uint32_t>((v >> 32) & 0xFFFFFFFFu));
}

bool valid_rec_type(std::uint8_t t) {
    return t >= static_cast<std::uint8_t>(Rec::OUT) &&
           t <= static_cast<std::uint8_t>(Rec::RESET);
}

bool write_all_fd(int fd, const std::uint8_t* data, std::size_t len) {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool read_all_fd(int fd, std::vector<std::uint8_t>& out) {
    std::uint8_t buf[16384];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.insert(out.end(), buf, buf + n);
        } else if (n == 0) {
            return true;
        } else {
            if (errno == EINTR) continue;
            return false;
        }
    }
}

} // namespace

struct Journal::Impl {
    int fd = -1;
    Opened opened;

    ~Impl() {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    void open_and_load(const std::string& path) {
        fd = ::open(path.c_str(), O_RDWR | O_APPEND);
        if (fd < 0) {
            if (errno != ENOENT) {
                throw std::runtime_error("cannot open journal " + path + ": " + std::strerror(errno));
            }
            fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND, 0644);
            if (fd < 0) {
                throw std::runtime_error("cannot create journal " + path + ": " + std::strerror(errno));
            }
            opened.created = true;
            return;
        }

        std::vector<std::uint8_t> data;
        if (!read_all_fd(fd, data)) {
            throw std::runtime_error("cannot read journal " + path + ": " + std::strerror(errno));
        }

        std::size_t off = 0;
        std::size_t truncate_to = data.size();
        const std::size_t total = data.size();

        while (off < total) {
            const std::size_t rem = total - off;
            if (rem < kHeaderSize) {
                // Partial header at end of file.
                opened.truncated = true;
                truncate_to = off;
                break;
            }

            const std::uint8_t* hdr = data.data() + off;
            if (hdr[0] != 'J' || hdr[1] != '1') {
                throw std::runtime_error("journal corrupt: bad magic at offset " + std::to_string(off));
            }
            if (!valid_rec_type(hdr[2]) || hdr[3] != 0) {
                throw std::runtime_error("journal corrupt: bad record type/reserved byte at offset " +
                                         std::to_string(off));
            }
            const std::uint32_t plen = read_u32_le(hdr + 4);
            if (plen > kMaxPayloadLen) {
                throw std::runtime_error("journal corrupt: payload length exceeds 65536 at offset " +
                                         std::to_string(off));
            }

            const std::size_t rec_size = kHeaderSize + static_cast<std::size_t>(plen) + kTrailerSize;
            if (rem < rec_size) {
                // Partial payload or CRC at end of file.
                opened.truncated = true;
                truncate_to = off;
                break;
            }

            const std::uint32_t stored_crc = read_u32_le(hdr + kHeaderSize + plen);
            const std::uint32_t calc_crc = crc32_ieee(hdr, kHeaderSize + plen);
            if (stored_crc != calc_crc) {
                if (off + rec_size == total) {
                    // Last record failed CRC -> truncate cleanly.
                    opened.truncated = true;
                    truncate_to = off;
                    break;
                }
                throw std::runtime_error("journal corrupt: bad CRC followed by more data at offset " +
                                         std::to_string(off));
            }

            Record rec;
            rec.type = static_cast<Rec>(hdr[2]);
            rec.utc_ns = read_u64_le(hdr + 8);
            rec.next_out = read_u32_le(hdr + 16);
            rec.next_in = read_u32_le(hdr + 20);
            rec.payload.assign(reinterpret_cast<const char*>(hdr + kHeaderSize), plen);
            opened.records.push_back(std::move(rec));
            off += rec_size;
        }

        if (opened.truncated) {
            if (::ftruncate(fd, static_cast<off_t>(truncate_to)) != 0) {
                throw std::runtime_error("journal ftruncate failed: " + std::string(std::strerror(errno)));
            }
        }
    }

    bool append(const Record& rec) {
        if (fd < 0) return false;
        const std::uint8_t t = static_cast<std::uint8_t>(rec.type);
        if (!valid_rec_type(t)) return false;
        if (rec.payload.size() > kMaxPayloadLen) return false;

        const std::uint32_t plen = static_cast<std::uint32_t>(rec.payload.size());
        std::vector<std::uint8_t> buf(kHeaderSize + plen + kTrailerSize);
        buf[0] = 'J';
        buf[1] = '1';
        buf[2] = t;
        buf[3] = 0;
        write_u32_le(buf.data() + 4, plen);
        write_u64_le(buf.data() + 8, rec.utc_ns);
        write_u32_le(buf.data() + 16, rec.next_out);
        write_u32_le(buf.data() + 20, rec.next_in);
        if (plen > 0) {
            std::memcpy(buf.data() + kHeaderSize, rec.payload.data(), plen);
        }
        const std::uint32_t crc = crc32_ieee(buf.data(), kHeaderSize + plen);
        write_u32_le(buf.data() + kHeaderSize + plen, crc);

        return write_all_fd(fd, buf.data(), buf.size());
    }
};

Journal::Journal(const std::string& path) : p_(std::make_unique<Impl>()) {
    p_->open_and_load(path);
}

Journal::~Journal() = default;

const Opened& Journal::opened() const {
    return p_->opened;
}

bool Journal::append(const Record& rec) {
    return p_->append(rec);
}

} // namespace kit
