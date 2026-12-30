// Protobuf's wire format, as much of it as the huddle's messages use. Pure.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace huddle::wire {

inline void varint(std::string &o, uint64_t v) {
    while (v > 127) {
        o += char(v & 127 | 128);
        v >>= 7;
    }
    o += char(v);
}
inline void num(std::string &o, uint32_t field, uint64_t v) {
    varint(o, uint64_t(field) << 3);
    varint(o, v);
}
inline void bytes(std::string &o, uint32_t field, std::string_view v) {
    varint(o, uint64_t(field) << 3 | 2);
    varint(o, v.size());
    o += v;
}

// Reads one message's fields in order; `ok` goes false on malformed input.
struct Reader {
    std::string_view in;
    bool             ok     = true;
    uint32_t         field  = 0;
    uint64_t         number = 0; // a varint field's value
    std::string_view data;       // a length-delimited field's

    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (in.empty())
                break;
            const auto c = uint8_t(in.front());
            in.remove_prefix(1);
            v |= uint64_t(c & 127) << shift;
            if (c < 128)
                return v;
        }
        ok = false;
        return 0;
    }
    bool skip(size_t n) {
        if (n > in.size())
            return ok = false;
        in.remove_prefix(n);
        return true;
    }
    bool next() {
        if (!ok || in.empty())
            return false;
        const uint64_t key = varint();
        field              = uint32_t(key >> 3);
        number             = 0;
        data               = {};
        switch (key & 7) {
        case 0:
            number = varint();
            return ok;
        case 1:
            if (in.size() >= 8)
                std::memcpy(&number, in.data(), 8); // a double's bits, as sent
            return skip(8);
        case 2: {
            const uint64_t n = varint();
            if (!ok || n > in.size())
                return ok = false;
            data = in.substr(0, size_t(n));
            in.remove_prefix(size_t(n));
            return true;
        }
        case 5:
            return skip(4);
        default:
            return ok = false;
        }
    }
};

template <class F>
bool each(std::string_view message, F &&f) {
    Reader r{message};
    while (r.next())
        if (!f(r))
            return false;
    return r.ok;
}

} // namespace huddle::wire
