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
    DataMessage   = 22,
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

// INDEX: a picture being sent. One camera can be several streams of a group,
// in different sizes. A shared screen's attendee ends in "#content".
struct VideoSource {
    uint32_t    stream = 0, group = 0, kbps = 0;
    int         width = 0, height = 0;
    std::string attendee, externalUser;
};

struct DataMessage { // from another client, by way of the server
    std::string topic, data, attendee;
};
struct Allocation {
    std::string label;
    uint32_t    stream = 0, group = 0;
};
inline constexpr std::string_view kCameraLabel = "AmazonChimeExpressVideo";
// My camera in an offer. After the first one it goes by the numbers the
// server allocated, or its picture is dropped at the next offer.
struct Camera {
    uint32_t kbps   = 0; // 0 = off
    uint32_t stream = 2, group = 2;
};

struct Frame {
    Type                     type   = Type::Join;
    uint32_t                 status = 0; // the error frame's (0 = none)
    std::string              error;
    Turn                     turn;        // JoinAck
    std::string              sdpAnswer;   // SubscribeAck
    std::vector<Allocation>  allocations; // SubscribeAck: the numbers my streams got
    std::vector<AudioStream> streams;     // AudioStreams
    std::vector<AudioLevel>  levels;      // AudioMetadata
    std::vector<VideoSource> videos;      // Index: all there are
    std::vector<DataMessage> messages;    // DataMessage
    uint32_t                 audioStatus = 0;
    bool                     ping        = false; // PingPong: a ping to answer
    uint32_t                 pingId      = 0;
};

// False for anything that isn't a whole, well-formed frame.
bool decode(std::string_view message, Frame &out);

std::string join(int64_t nowMs);
// The offer: my microphone, everyone's mix, my camera while it is on,
// and the video streams to receive, one per video section (0 = none in it).
std::string subscribe(
    int64_t                      nowMs,
    std::string_view             sdpOffer,
    std::string_view             audioHost,
    std::string_view             attendee,
    bool                         muted,
    const std::vector<uint32_t> &receive = {},
    Camera                       camera  = {}
);
std::string mute(int64_t nowMs, bool muted);
std::string pingPong(int64_t nowMs, bool pong, uint32_t id);
// To everyone else in the meeting; at most 2 KB.
std::string dataMessage(int64_t nowMs, std::string_view topic, std::string_view data);
std::string leave(int64_t nowMs);

} // namespace huddle::chime
