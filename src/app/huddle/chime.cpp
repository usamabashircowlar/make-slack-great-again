#include "app/huddle/chime.h"

namespace huddle::chime {

namespace {

constexpr char kRtc = 0x05;

void varint(std::string &o, uint64_t v) {
    while (v > 127) {
        o += char(v & 127 | 128);
        v >>= 7;
    }
    o += char(v);
}
void num(std::string &o, uint32_t field, uint64_t v) {
    varint(o, uint64_t(field) << 3);
    varint(o, v);
}
void bytes(std::string &o, uint32_t field, std::string_view v) {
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

std::string frame(int64_t nowMs, Type type, uint32_t bodyField, std::string_view body) {
    std::string o(1, kRtc);
    num(o, 1, uint64_t(nowMs));
    num(o, 2, uint64_t(type));
    if (bodyField)
        bytes(o, bodyField, body);
    return o;
}

} // namespace

bool decode(std::string_view message, Frame &out) {
    out = {};
    // 0x02 is the older name of the same frame.
    if (message.empty() || (message[0] != kRtc && message[0] != 0x02))
        return false;
    bool       typed = false;
    const bool ok    = each(message.substr(1), [&](Reader &r) {
        switch (r.field) {
        case 2:
            out.type = Type(r.number);
            typed    = true;
            return true;
        case 3:
            return each(r.data, [&](Reader &e) {
                if (e.field == 1)
                    out.status = uint32_t(e.number);
                else if (e.field == 2)
                    out.error = e.data;
                return true;
            });
        case 5: // joinack
            return each(r.data, [&](Reader &a) {
                return a.field != 1 || each(a.data, [&](Reader &t) {
                           if (t.field == 1)
                               out.turn.user = t.data;
                           else if (t.field == 2)
                               out.turn.password = t.data;
                           else if (t.field == 4)
                               out.turn.uris.emplace_back(t.data);
                           return true;
                       });
            });
        case 7: // suback
            return each(r.data, [&](Reader &a) {
                if (a.field == 3)
                    out.sdpAnswer = a.data;
                if (a.field != 2)
                    return true;
                Allocation al;
                if (!each(a.data, [&](Reader &s) {
                        if (s.field == 1)
                            al.label = s.data;
                        else if (s.field == 2)
                            al.stream = uint32_t(s.number);
                        else if (s.field == 3)
                            al.group = uint32_t(s.number);
                        return true;
                    }))
                    return false;
                out.allocations.push_back(std::move(al));
                return true;
            });
        case 8: // index
            return each(r.data, [&](Reader &a) {
                if (a.field != 2)
                    return true;
                VideoSource v;
                bool        video = true;
                if (!each(a.data, [&](Reader &s) {
                        switch (s.field) {
                        case 1:
                            v.stream = uint32_t(s.number);
                            break;
                        case 3:
                            v.kbps = uint32_t(s.number);
                            break;
                        case 6:
                            v.group = uint32_t(s.number);
                            break;
                        case 8:
                            v.attendee = s.data;
                            break;
                        case 9:
                            video = s.number == 2;
                            break;
                        case 10:
                            v.externalUser = s.data;
                            break;
                        case 11:
                            v.width = int(s.number & 0xffff);
                            break;
                        case 12:
                            v.height = int(s.number & 0xffff);
                            break;
                        default:
                            break;
                        }
                        return true;
                    }))
                    return false;
                if (video && v.stream)
                    out.videos.push_back(std::move(v));
                return true;
            });
        case 18: // audio_metadata
            return each(r.data, [&](Reader &a) {
                if (a.field != 1)
                    return true;
                AudioLevel l;
                if (!each(a.data, [&](Reader &s) {
                        if (s.field == 1)
                            l.id = uint32_t(s.number);
                        else if (s.field == 2)
                            l.volume = int(s.number & 127);
                        else if (s.field == 3)
                            l.muted = s.number != 0;
                        return true;
                    }))
                    return false;
                out.levels.push_back(l);
                return true;
            });
        case 19: // audio_stream_id_info
            return each(r.data, [&](Reader &a) {
                if (a.field != 1)
                    return true;
                AudioStream st;
                if (!each(a.data, [&](Reader &s) {
                        switch (s.field) {
                        case 1:
                            st.id = uint32_t(s.number);
                            break;
                        case 2:
                            st.attendee = s.data;
                            break;
                        case 3:
                            st.muted = s.number != 0;
                            break;
                        case 4:
                            st.externalUser = s.data;
                            break;
                        default:
                            break;
                        }
                        return true;
                    }))
                    return false;
                out.streams.push_back(std::move(st));
                return true;
            });
        case 20: // ping_pong
            return each(r.data, [&](Reader &p) {
                if (p.field == 1)
                    out.ping = p.number == 1;
                else if (p.field == 2)
                    out.pingId = uint32_t(p.number);
                return true;
            });
        case 21: // audio_status
            return each(r.data, [&](Reader &a) {
                if (a.field == 1)
                    out.audioStatus = uint32_t(a.number);
                return true;
            });
        default:
            return true;
        }
    });
    return ok && typed;
}

std::string join(int64_t nowMs) {
    std::string client, body;
    bytes(client, 5, "Linux");
    bytes(client, 7, "amazon-chime-sdk-cpp");
    bytes(client, 8, "0.18.1");
    num(body, 1, 2);  // protocol_version
    num(body, 2, 25); // max_num_of_videos
    num(body, 3, 2);  // HAS_STREAM_UPDATE: who is here
    bytes(body, 4, client);
    return frame(nowMs, Type::Join, 4, body);
}

std::string subscribe(
    int64_t                      nowMs,
    std::string_view             sdpOffer,
    std::string_view             audioHost,
    std::string_view             attendee,
    bool                         muted,
    const std::vector<uint32_t> &receive,
    Camera                       camera
) {
    std::string mic, body;
    num(mic, 1, 1); // stream_id
    num(mic, 2, 15);
    num(mic, 3, 600);
    bytes(mic, 4, "AmazonChimeExpressAudio");
    num(mic, 6, 1); // group_id
    num(mic, 7, 400000);
    bytes(mic, 8, attendee);
    num(mic, 9, 1);                    // audio
    num(body, 1, camera.kbps ? 3 : 1); // DUPLEX : RX
    bytes(body, 2, mic);
    if (camera.kbps) {
        std::string cam;
        num(cam, 1, camera.stream);
        num(cam, 2, 30);
        num(cam, 3, camera.kbps);
        bytes(cam, 4, kCameraLabel);
        num(cam, 6, camera.group);
        num(cam, 7, uint64_t(camera.kbps) * 1000);
        bytes(cam, 8, attendee);
        num(cam, 9, 2); // video
        bytes(body, 2, cam);
    }
    for (const uint32_t id : receive)
        num(body, 3, id);
    bytes(body, 4, sdpOffer);
    bytes(body, 5, audioHost);
    num(body, 6, 0);
    num(body, 7, muted);
    return frame(nowMs, Type::Subscribe, 6, body);
}

std::string mute(int64_t nowMs, bool muted) {
    std::string body;
    num(body, 1, muted);
    return frame(nowMs, Type::AudioControl, 17, body);
}

std::string pingPong(int64_t nowMs, bool pong, uint32_t id) {
    std::string body;
    num(body, 1, pong ? 2 : 1);
    num(body, 2, id);
    return frame(nowMs, Type::PingPong, 20, body);
}

std::string leave(int64_t nowMs) {
    return frame(nowMs, Type::Leave, 11, {});
}

} // namespace huddle::chime
