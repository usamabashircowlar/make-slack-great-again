// The wire format of a huddle's signaling: Amazon Chime's SdkSignalFrame
// (SignalingProtocol.proto in aws/amazon-chime-sdk-js), only the frames and
// fields a call needs, so without a protobuf library. Every WebSocket message
// is one type byte (0x05, "RTC") and a frame. Pure: no I/O.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace huddle::chime {

enum class Type : uint32_t {
    Join          = 1,
    JoinAck       = 2,
    Subscribe     = 3,
    SubscribeAck  = 4,
    Index         = 5,
    Leave         = 9,
    LeaveAck      = 10,
    AudioControl  = 16,
    AudioMetadata = 17,
    AudioStreams  = 18,
    PingPong      = 19,
    AudioStatus   = 20,
};

struct Turn {
    std::string              user, password;
    std::vector<std::string> uris;
};
// AUDIO_STREAM_ID_INFO: a stream that names its attendee came (or is still
// here); one with only `muted` was muted or unmuted; one with neither is gone.
struct AudioStream {
    uint32_t    id = 0;
    std::string attendee, externalUser;
    int         muted = -1; // -1 = not said
};
// AUDIO_METADATA: how loud a stream is; only what the frame says.
struct AudioLevel {
    uint32_t id     = 0;
    int      volume = -1; // the level in -dBov: 0 loudest, 127 silence
    int      muted  = -1;
};

struct Frame {
    Type                     type   = Type::Join;
    uint32_t                 status = 0; // the error frame's (0 = none)
    std::string              error;
    Turn                     turn;      // JoinAck
    std::string              sdpAnswer; // SubscribeAck
    std::vector<AudioStream> streams;   // AudioStreams
    std::vector<AudioLevel>  levels;    // AudioMetadata
    uint32_t                 audioStatus = 0;
    bool                     ping        = false; // PingPong: a ping to answer
    uint32_t                 pingId      = 0;
};

// False for anything that isn't a whole, well-formed frame.
bool decode(std::string_view message, Frame &out);

std::string join(int64_t nowMs);
// The audio offer: my microphone's stream and everyone's mix.
std::string subscribe(
    int64_t          nowMs,
    std::string_view sdpOffer,
    std::string_view audioHost,
    std::string_view attendee,
    bool             muted
);
std::string mute(int64_t nowMs, bool muted);
std::string pingPong(int64_t nowMs, bool pong, uint32_t id);
std::string leave(int64_t nowMs);

} // namespace huddle::chime
