#include "steamlink/discovery.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace steamlink {
namespace {
constexpr std::array<std::uint8_t, 8> signature{0xff,0xff,0xff,0xff,0x21,0x4c,0x5f,0xa0};
struct Field { std::uint32_t number = 0; unsigned wire = 0; std::uint64_t value = 0; Bytes bytes; };
class Reader {
public:
    explicit Reader(const Bytes& bytes) : bytes_(bytes) {}
    bool done() const { return cursor_ == bytes_.size(); }
    Field next() {
        Field field;
        const auto tag = varint();
        if ((tag >> 3) == 0 || (tag >> 3) > 0x1fffffff) fail("invalid protobuf field number");
        field.number = static_cast<std::uint32_t>(tag >> 3);
        field.wire = static_cast<unsigned>(tag & 7);
        switch (field.wire) {
        case 0: field.value = varint(); break;
        case 1: skip(8); break;
        case 5: skip(4); break;
        case 2: {
            const auto length = varint();
            if (length > bytes_.size() - cursor_) fail("truncated protobuf bytes");
            const auto size = static_cast<std::size_t>(length);
            field.bytes.assign(bytes_.begin() + cursor_, bytes_.begin() + cursor_ + size);
            cursor_ += size;
            break;
        }
        default: fail("unsupported protobuf wire type");
        }
        return field;
    }
private:
    const Bytes& bytes_;
    std::size_t cursor_ = 0;
    [[noreturn]] static void fail(const char* text) { throw std::runtime_error(text); }
    void skip(std::size_t count) {
        if (count > bytes_.size() - cursor_) fail("truncated fixed-width protobuf field");
        cursor_ += count;
    }
    std::uint64_t varint() {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 10; ++i) {
            if (done()) fail("truncated protobuf varint");
            const auto byte = bytes_[cursor_++];
            if (i == 9 && byte > 1) fail("protobuf varint overflow");
            value |= std::uint64_t(byte & 0x7f) << (7 * i);
            if (!(byte & 0x80)) return value;
        }
        fail("protobuf varint overflow");
    }
};
void require_wire(const Field& field, unsigned wire) {
    if (field.wire != wire) throw std::runtime_error("wrong wire type for known field");
}
std::uint32_t uint32(const Field& field) {
    require_wire(field, 0);
    if (field.value > std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error("uint32 field overflow");
    return static_cast<std::uint32_t>(field.value);
}
std::uint32_t read_le32(const Bytes& bytes, std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4)
        throw std::runtime_error("truncated packet length");
    return std::uint32_t(bytes[offset]) | (std::uint32_t(bytes[offset+1]) << 8)
        | (std::uint32_t(bytes[offset+2]) << 16) | (std::uint32_t(bytes[offset+3]) << 24);
}
void le32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8*i)));
}
void varint(Bytes& bytes, std::uint64_t value) {
    do {
        auto byte = static_cast<std::uint8_t>(value & 0x7f);
        value >>= 7;
        bytes.push_back(value ? byte | 0x80 : byte);
    } while (value);
}
void field(Bytes& bytes, unsigned number, std::uint64_t value) {
    varint(bytes, std::uint64_t(number) << 3);
    varint(bytes, value);
}
} // namespace

bool decode_packet(const Bytes& bytes, Packet& out, std::string& error) {
    error.clear();
    try {
        if (bytes.size() < 16 || bytes.size() > max_datagram)
            throw std::runtime_error("packet size outside UDP discovery bounds");
        if (!std::equal(signature.begin(), signature.end(), bytes.begin()))
            throw std::runtime_error("not a Steam discovery packet");
        const auto header_size = read_le32(bytes, 8);
        if (header_size > bytes.size() - 16) throw std::runtime_error("truncated packet header");
        const std::size_t body_offset = 12 + header_size;
        const auto body_size = read_le32(bytes, body_offset);
        if (body_size != bytes.size() - body_offset - 4)
            throw std::runtime_error("body length does not match datagram");
        Packet packet;
        Bytes header(bytes.begin()+12, bytes.begin()+body_offset);
        Reader reader(header);
        while (!reader.done()) {
            const auto f = reader.next();
            if (f.number == 1 || f.number == 3) {
                require_wire(f, 0);
                if (f.number == 1) packet.header.client_id = f.value;
                else packet.header.instance_id = f.value;
            } else if (f.number == 2) packet.header.message_type = uint32(f);
        }
        packet.body.assign(bytes.begin()+body_offset+4, bytes.end());
        out = std::move(packet);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}

bool decode_status(const Bytes& bytes, Status& out, std::string& error) {
    error.clear();
    try {
        if (bytes.size() > max_datagram) throw std::runtime_error("status too large");
        Status status;
        Reader reader(bytes);
        while (!reader.done()) {
            const auto f = reader.next();
            switch (f.number) {
            case 3: {
                const auto port = uint32(f);
                if (port > 65535) throw std::runtime_error("invalid connect port");
                status.connect_port = static_cast<std::uint16_t>(port);
                break;
            }
            case 4:
                require_wire(f, 2);
                if (f.bytes.size() > 1024) throw std::runtime_error("hostname too long");
                status.hostname.assign(f.bytes.begin(), f.bytes.end());
                break;
            case 6: status.enabled_services = uint32(f); break;
            case 23: status.supported_services = uint32(f); break;
            case 13: require_wire(f, 0); status.screen_locked = f.value != 0; break;
            case 22: require_wire(f, 0); status.remoteplay_active = f.value != 0; break;
            default: break;
            }
        }
        out = std::move(status);
        return true;
    } catch (const std::runtime_error& e) { error = e.what(); return false; }
}

Bytes encode_packet(std::uint64_t client_id, std::uint32_t message_type,
                    std::uint64_t instance_id, const Bytes& body) {
    // The official client headers carry only [client_id, message type];
    // instance_id is kept in the API but not serialized.
    (void)instance_id;
    Bytes header;
    field(header, 1, client_id);
    field(header, 2, message_type);
    Bytes packet(signature.begin(), signature.end());
    le32(packet, static_cast<std::uint32_t>(header.size()));
    packet.insert(packet.end(), header.begin(), header.end());
    le32(packet, static_cast<std::uint32_t>(body.size()));
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

Bytes encode_discovery(std::uint64_t client_id, std::uint64_t instance_id, std::uint32_t sequence) {
    Bytes body;
    field(body, 1, sequence);
    return encode_packet(client_id, 0, instance_id, body);
}

std::string printable(const std::string& value) {
    std::string result;
    for (unsigned char c : value) result += (c >= 32 && c != 127) ? char(c) : '?';
    return result;
}
} // namespace steamlink
