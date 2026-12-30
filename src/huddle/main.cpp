// msga-huddle: the media half of a huddle — microphone, speakers, echo
// cancellation, Opus, ICE/DTLS/SRTP — over Google's WebRTC. msga starts one
// per call and does the rest itself (Slack, the signaling, the windows), so a
// fault here ends a call and never msga, and nothing of a Slack sign-in
// reaches this process: only the call's own TURN password.
//
// One line per message, "word argument"; SDP travels in base64.
//   in   user U | pass P | uri TURN-URI   the relay (uri: once each)
//        go            connect: answers with "offer"
//        answer B64    the server's answer
//        mute 0|1      silence goes on being sent: the server drops who stops
//        mic N | speaker N    a device by its number below; -1 = the system's
//        devices       lists them again
//        camera N | camera off    sends that camera's picture (-1 = the first)
//        screen        shows the desktop's picker and sends what is picked,
//                      in the camera's place: a process of its own does this,
//                      started with --silent (no microphone, no speakers)
//        watch SLOT:STREAM,…      the video streams to receive, each into its
//                                 slot (1..11); every change is a new "offer"
//        size SLOT W H            the largest picture that slot can show
//        got SLOT                 its last picture was read: send the next
//        quit          (or the end of stdin)
//   out  mic N NAME | speaker N NAME | devices-end
//        camera N NAME (before devices-end)
//        offer B64 SENDING IDS    IDS: the stream of every video section in
//                                 order, 0 for one that receives nothing
//        frame SLOT W H           a picture is in the slot's shared memory
//        screen-on MONITOR X Y W H | screen-off WHY    picked, and the first picture is here;
//                                 over: "cancelled", "ended" or what failed
//        camera-off TEXT          the camera could not be used
//        state new|connecting|connected|disconnected|failed|closed
//        level N       my microphone, 0..100, while it changes
//        error TEXT    the call can't go on
//        warn TEXT
//
// Pictures go through memory msga made and passed as file descriptor 3:
// app/huddle/frames.h. Slot 0 is my own camera, as in a mirror, or the screen
// I share.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "api/audio/audio_device.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/audio/create_audio_device_module.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/jsep.h"
#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/peer_connection_interface.h"
#include "api/units/time_delta.h"
#include "api/video/adapted_video_track_source.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "modules/audio_device/include/audio_device_default.h"
#include "modules/video_capture/video_capture.h"
#include "modules/video_capture/video_capture_factory.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread.h"
#include "rtc_base/time_utils.h"
#include "third_party/libyuv/include/libyuv.h"

#include "../app/huddle/frames.h"
#include "screen.h"

using namespace webrtc;

namespace {

// One write per line: they come from several threads.
void say(std::string line) {
    line += '\n';
    for (size_t at = 0; at < line.size();) {
        const ssize_t n = ::write(1, line.data() + at, line.size() - at);
        if (n <= 0)
            _exit(0); // msga is gone
        at += size_t(n);
    }
}

constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encode64(std::string_view in) {
    std::string out;
    uint32_t    v    = 0;
    int         bits = 0;
    for (const unsigned char c : in) {
        v = v << 8 | c;
        for (bits += 8; bits >= 6;)
            out += kB64[v >> (bits -= 6) & 63];
    }
    if (bits)
        out += kB64[v << (6 - bits) & 63];
    while (out.size() % 4)
        out += '=';
    return out;
}
std::string decode64(std::string_view in) {
    std::string out;
    uint32_t    v    = 0;
    int         bits = 0;
    for (const char c : in) {
        const char *p = c ? std::strchr(kB64, c) : nullptr;
        if (!p)
            break;
        v = v << 6 | uint32_t(p - kB64);
        if ((bits += 6) >= 8)
            out += char(v >> (bits -= 8) & 255);
    }
    return out;
}

// No sound server, or a test (MSGA_HUDDLE_SILENT): silence out, nothing
// played, at the pace of a real device.
class SilentDevice : public webrtc_impl::AudioDeviceModuleDefault<AudioDeviceModule> {
public:
    ~SilentDevice() override {
        _on = false;
        if (_thread)
            _thread->Stop();
    }
    int32_t RegisterAudioCallback(AudioTransport *t) override {
        _transport = t;
        if (t && !_thread) {
            _on     = true;
            _thread = Thread::Create();
            _thread->Start();
            _thread->PostTask([this] { tick(); });
        }
        return 0;
    }

private:
    void tick() {
        if (!_on)
            return;
        static int16_t mic[480], out[960];
        if (AudioTransport *t = _transport) {
            uint32_t level = 0;
            size_t   n     = 0;
            int64_t  a = 0, b = 0;
            t->RecordedDataIsAvailable(mic, 480, 2, 1, 48000, 0, 0, 0, false, level);
            t->NeedMorePlayData(480, 2, 1, 48000, out, n, &a, &b);
        }
        _thread->PostDelayedHighPrecisionTask([this] { tick(); }, TimeDelta::Millis(10));
    }
    std::atomic<AudioTransport *> _transport{nullptr};
    std::atomic<bool>             _on{false};
    std::unique_ptr<Thread>       _thread;
};

struct StderrLog : LogSink { // $MSGA_HUDDLE_LOG
    void OnLogMessage(const LogLineRef &line) override {
        std::fputs(line.DefaultLogLine().c_str(), stderr);
    }
};

const char *stateName(PeerConnectionInterface::PeerConnectionState s) {
    using S = PeerConnectionInterface::PeerConnectionState;
    switch (s) {
    case S::kNew:
        return "new";
    case S::kConnecting:
        return "connecting";
    case S::kConnected:
        return "connected";
    case S::kDisconnected:
        return "disconnected";
    case S::kFailed:
        return "failed";
    case S::kClosed:
        return "closed";
    }
    return "new";
}

struct OnSdp : CreateSessionDescriptionObserver {
    std::function<void(SessionDescriptionInterface *)> then;
    void OnSuccess(SessionDescriptionInterface *d) override { then(d); }
    void OnFailure(RTCError e) override { say(std::string("error offer: ") + e.message()); }
};
struct OnSet : SetSessionDescriptionObserver {
    void OnSuccess() override {}
    void OnFailure(RTCError e) override { say(std::string("error sdp: ") + e.message()); }
};

// My microphone's peak, for the "you are talking" ring.
class Meter : public AudioTrackSinkInterface {
public:
    void OnData(const void *data, int bits, int, size_t channels, size_t frames) override {
        if (bits != 16)
            return;
        const auto *s = static_cast<const int16_t *>(data);
        for (size_t i = 0; i < channels * frames; ++i)
            _peak = std::max(_peak, std::abs(int(s[i])));
        if (++_blocks < 10) // ten a second
            return;
        const int level = _peak * 100 / 32768;
        if (level != _said)
            say("level " + std::to_string(_said = level));
        _peak = _blocks = 0;
    }

private:
    int _peak = 0, _blocks = 0, _said = -1;
};

// One slot of the shared memory: a stream's pictures, shrunk to what msga
// shows. The next one goes out once msga has read the last (`got`); those in
// between are dropped, so a slow window never builds up a queue.
class Slot : public VideoSinkInterface<VideoFrame> {
public:
    void init(int index, uint32_t *pixels) {
        _index  = index;
        _pixels = pixels;
        _mirror = index == 0;
    }
    void size(int w, int h) {
        _w = std::clamp(w, 16, huddle::frames::kMaxW);
        _h = std::clamp(h, 16, huddle::frames::kMaxH);
    }
    void got() { _free = true; }
    void asIs() { _mirror = false; }
    void OnFrame(const VideoFrame &f) override {
        if (!_pixels || !_free.exchange(false))
            return;
        scoped_refptr<I420BufferInterface> b = f.video_frame_buffer()->ToI420();
        if (b && f.rotation() != kVideoRotation_0)
            b = I420Buffer::Rotate(*b, f.rotation());
        if (!b || b->width() <= 0 || b->height() <= 0) {
            _free = true;
            return;
        }
        const double k = std::min({1.0, double(_w) / b->width(), double(_h) / b->height()});
        const int    w = std::max(2, int(b->width() * k)), h = std::max(2, int(b->height() * k));
        if (w != b->width() || h != b->height()) {
            auto s = I420Buffer::Create(w, h);
            s->ScaleFrom(*b);
            b = s;
        }
        if (_mirror) { // into another picture: in place it would mirror its own half
            auto m = I420Buffer::Create(w, h);
            libyuv::I420Mirror(
                b->DataY(),
                b->StrideY(),
                b->DataU(),
                b->StrideU(),
                b->DataV(),
                b->StrideV(),
                m->MutableDataY(),
                m->StrideY(),
                m->MutableDataU(),
                m->StrideU(),
                m->MutableDataV(),
                m->StrideV(),
                w,
                h
            );
            b = m;
        }
        auto *out = reinterpret_cast<uint8_t *>(_pixels);
        libyuv::I420ToARGB(
            b->DataY(),
            b->StrideY(),
            b->DataU(),
            b->StrideU(),
            b->DataV(),
            b->StrideV(),
            out,
            w * 4,
            w,
            h
        );

        say("frame " + std::to_string(_index) + " " + std::to_string(w) + " " + std::to_string(h));
    }

private:
    int               _index  = 0;
    uint32_t         *_pixels = nullptr;
    bool              _mirror = false;
    std::atomic<int>  _w{640}, _h{360};
    std::atomic<bool> _free{true};
};

// The camera, or with $MSGA_HUDDLE_PICTURE a moving test card. Also what the
// peer connection sends, and slot 0's picture.
class Camera : public AdaptedVideoTrackSource, public VideoSinkInterface<VideoFrame> {
public:
    explicit Camera(Slot *preview) : _preview(preview) {}
    ~Camera() override { stop(); }

    static void list() {
        std::unique_ptr<VideoCaptureModule::DeviceInfo> info(
            VideoCaptureFactory::CreateDeviceInfo()
        );
        for (uint32_t i = 0; info && i < info->NumberOfDevices(); ++i) {
            char name[256] = {}, id[256] = {};
            // One webcam is several devices; the others have no picture formats.
            if (!info->GetDeviceName(i, name, sizeof name, id, sizeof id) &&
                info->NumberOfCapabilities(id) > 0)
                say("camera " + std::to_string(i) + " " + name);
        }
    }
    bool start(int number) {
        stop();
        if (std::getenv("MSGA_HUDDLE_PICTURE")) {
            _card = Thread::Create();
            _card->Start();
            _card->PostTask([this] { card(0); });
            return true;
        }
        std::unique_ptr<VideoCaptureModule::DeviceInfo> info(
            VideoCaptureFactory::CreateDeviceInfo()
        );
        for (uint32_t i = 0; info && i < info->NumberOfDevices(); ++i) {
            char name[256] = {}, id[256] = {};
            if ((number >= 0 && int(i) != number) ||
                info->GetDeviceName(i, name, sizeof name, id, sizeof id) ||
                info->NumberOfCapabilities(id) <= 0)
                continue;
            VideoCaptureCapability want, best;
            want.width     = 1280;
            want.height    = 720;
            want.maxFPS    = 30;
            want.videoType = VideoType::kMJPEG;
            if (info->GetBestMatchedCapability(id, want, best) < 0)
                best = want;
            _device = VideoCaptureFactory::Create(id);
            if (!_device)
                continue;
            _device->RegisterCaptureDataCallback(
                static_cast<VideoSinkInterface<VideoFrame> *>(this)
            );
            if (!_device->StartCapture(best))
                return true;
            stop(); // in use by another program, most likely
        }
        return false;
    }
    void stop() {
        if (_device) {
            _device->StopCapture();
            _device->DeRegisterCaptureDataCallback();
            _device = nullptr;
        }
        if (_card) {
            _card->Stop();
            _card = nullptr;
        }
    }

    void OnFrame(const VideoFrame &f) override {
        _preview->OnFrame(f);
        int w = 0, h = 0, cw = 0, ch = 0, cx = 0, cy = 0;
        if (!AdaptFrame(f.width(), f.height(), f.timestamp_us(), &w, &h, &cw, &ch, &cx, &cy))
            return; // the encoder wants fewer
        if (w == f.width() && h == f.height())
            return AdaptedVideoTrackSource::OnFrame(f);
        auto from = f.video_frame_buffer()->ToI420();
        auto to   = I420Buffer::Create(w, h);
        to->CropAndScaleFrom(*from, cx, cy, cw, ch);
        AdaptedVideoTrackSource::OnFrame(
            VideoFrame::Builder()
                .set_video_frame_buffer(to)
                .set_rotation(f.rotation())
                .set_timestamp_us(f.timestamp_us())
                .build()
        );
    }
    SourceState         state() const override { return kLive; }
    bool                remote() const override { return false; }
    bool                is_screencast() const override { return false; }
    std::optional<bool> needs_denoising() const override { return std::nullopt; }

private:
    void card(int n) {
        constexpr int kW = 640, kH = 360;
        auto          b = I420Buffer::Create(kW, kH);
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x)
                b->MutableDataY()[y * b->StrideY() + x] = uint8_t(60 + (x + n * 4) % kW / 5);
        for (int y = 0; y < 80; ++y) // a white corner, top left: which way round it is
            std::memset(b->MutableDataY() + y * b->StrideY(), 235, 80);
        for (int y = 0; y < kH / 2; ++y)
            for (int x = 0; x < kW / 2; ++x) {
                const bool corner                       = x < 40 && y < 40;
                b->MutableDataU()[y * b->StrideU() + x] = corner ? 128 : y < kH / 4 ? 90 : 170;
                b->MutableDataV()[y * b->StrideV() + x] = corner ? 128 : x < kW / 4 ? 90 : 170;
            }
        OnFrame(
            VideoFrame::Builder().set_video_frame_buffer(b).set_timestamp_us(TimeMicros()).build()
        );
        _card->PostDelayedHighPrecisionTask([this, n] { card(n + 1); }, TimeDelta::Millis(40));
    }
    Slot                             *_preview;
    scoped_refptr<VideoCaptureModule> _device;
    std::unique_ptr<Thread>           _card;
};

// What is on the shared screen. The desktop only sends what changed, so the
// last picture is sent again now and then: someone who joins sees it too.
class SharedScreen : public AdaptedVideoTrackSource {
public:
    // `on` runs once, with the first picture.
    SharedScreen(Slot *preview, std::function<void()> on)
        : _preview(preview), _whenOn(std::move(on)),
          _screen(
              [this](const uint8_t *px, int stride, int w, int h, bool redFirst) {
                  take(px, stride, w, h, redFirst);
              },
              [](const char *why) { say(std::string("screen-off ") + why); }
          ) {}
    ~SharedScreen() override {
        if (_again)
            _again->Stop();
    }
    void start() {
        _again = Thread::Create();
        _again->Start();
        _again->PostDelayedTask([this] { again(); }, TimeDelta::Millis(kAgainMs));
        _screen.start();
    }
    SourceState         state() const override { return kLive; }
    bool                remote() const override { return false; }
    bool                is_screencast() const override { return true; }
    std::optional<bool> needs_denoising() const override { return false; }

private:
    static constexpr int kAgainMs = 500, kFastestMs = 1000 / 16;
    void                 take(const uint8_t *px, int stride, int w, int h, bool redFirst) {
        const int64_t now = TimeMillis();
        if (now - _sentAt < kFastestMs)
            _skipped = true; // …but its last state isn't lost: again() has it
        w &= ~1;
        h &= ~1;
        auto full = I420Buffer::Create(w, h);
        (redFirst ? libyuv::ABGRToI420 : libyuv::ARGBToI420)(
            px,
            stride,
            full->MutableDataY(),
            full->StrideY(),
            full->MutableDataU(),
            full->StrideU(),
            full->MutableDataV(),
            full->StrideV(),
            w,
            h
        );
        // Text stays sharp up to the size everyone's client shows.
        const double k =
            std::min({1.0, double(huddle::frames::kMaxW) / w, double(huddle::frames::kMaxH) / h});
        scoped_refptr<I420Buffer> out = full;
        if (k < 1) {
            out = I420Buffer::Create(int(w * k) & ~1, int(h * k) & ~1);
            out->ScaleFrom(*full);
        }
        MutexLock lock(&_mutex);
        _last = out;
        if (!std::exchange(_on, true)) {
            const huddle::Screen::Place at = _screen.place();
            say("screen-on " + std::to_string(at.monitor) + " " + std::to_string(at.x) + " " +
                std::to_string(at.y) + " " + std::to_string(at.w) + " " + std::to_string(at.h));
            _whenOn();
        }
        if (now - _sentAt >= kFastestMs)
            sendLast(now);
    }
    void again() {
        {
            MutexLock     lock(&_mutex);
            const int64_t now = TimeMillis();
            if (_last && (_skipped || now - _sentAt >= kAgainMs))
                sendLast(now);
        }
        _again->PostDelayedTask([this] { again(); }, TimeDelta::Millis(100));
    }
    void sendLast(int64_t now) {
        _sentAt            = now;
        _skipped           = false;
        const VideoFrame f = VideoFrame::Builder()
                                 .set_video_frame_buffer(_last)
                                 .set_timestamp_us(TimeMicros())
                                 .build();
        _preview->OnFrame(f);
        OnFrame(f);
    }

    Slot                     *_preview;
    std::function<void()>     _whenOn;
    Mutex                     _mutex;
    scoped_refptr<I420Buffer> _last;
    std::atomic<int64_t>      _sentAt{0};
    std::atomic<bool>         _skipped{false};
    bool                      _on = false;
    std::unique_ptr<Thread>   _again;
    huddle::Screen            _screen; // last: it stops first
};

struct OnAnswer : SetSessionDescriptionObserver {
    std::function<void()> then;
    void                  OnSuccess() override { then(); }
    void OnFailure(RTCError e) override { say(std::string("error answer: ") + e.message()); }
};

class Call : public PeerConnectionObserver {
public:
    Call(Thread *signaling, uint32_t *memory) : _signaling(signaling) {
        for (int i = 0; i < huddle::frames::kSlots; ++i)
            _slots[i].init(i, memory ? memory + size_t(i) * huddle::frames::kSlotPixels : nullptr);
    }
    Slot *slot(int i) { return i >= 0 && i < huddle::frames::kSlots ? &_slots[i] : nullptr; }

    PeerConnectionInterface::IceServer relay;

    void connect(PeerConnectionFactoryInterface &factory) {
        PeerConnectionInterface::RTCConfiguration c;
        c.sdp_semantics = SdpSemantics::kUnifiedPlan;
        c.type          = PeerConnectionInterface::kRelay; // Chime has no other way in
        c.bundle_policy = PeerConnectionInterface::kBundlePolicyMaxBundle;
        c.servers.push_back(relay);
        auto made = factory.CreatePeerConnectionOrError(c, PeerConnectionDependencies(this));
        if (!made.ok())
            return say(std::string("error peer: ") + made.error().message());
        _pc = made.MoveValue();
        // WebRTC feels its way up from 300 kbit/s: a screen's first picture
        // would take seconds. The estimate corrects this at once if need be.
        BitrateSettings rate;
        rate.start_bitrate_bps = (_shared ? huddle::frames::kScreenKbps : 1000) * 1000;
        _pc->SetBitrate(rate);
        AudioOptions o;
        o.echo_cancellation = o.noise_suppression = o.auto_gain_control = o.highpass_filter = true;
        _mic = factory.CreateAudioTrack("mic", factory.CreateAudioSource(o).get());
        _mic->set_enabled(!_muted);
        _mic->AddSink(&_meter);
        _pc->AddTrack(_mic, {"huddle"});
        _factory = &factory;
        negotiate(true);
    }
    // -2: off.
    void camera(int number) {
        _cameraOn = false;
        if (number > -2) {
            if (!_camera)
                _camera = make_ref_counted<Camera>(&_slots[0]);
            _cameraOn = _camera->start(number);
            if (!_cameraOn)
                say("camera-off it could not be opened");
        } else if (_camera) {
            _camera->stop();
        }
        negotiate();
    }
    void screen() {
        if (_shared)
            return;
        _slots[0].asIs();
        _shared = make_ref_counted<SharedScreen>(&_slots[0], [this] {
            _signaling->PostTask([this] { // the offer was ready before the choice
                _picked = true;
                if (std::exchange(_held, false))
                    sendOffer();
            });
        });
        _shared->start();
        _cameraOn = true; // it goes where the camera would
        negotiate();
    }
    void watch(std::string_view list) {
        std::vector<Watch> now;
        while (!list.empty()) {
            const std::string one(list.substr(0, list.find(',')));
            list.remove_prefix(std::min(list.size(), one.size() + 1));
            const size_t colon = one.find(':');
            const int    slot  = std::atoi(one.c_str());
            if (colon != one.npos && slot > 0 && slot < huddle::frames::kSlots)
                now.push_back({slot, uint32_t(std::strtoul(one.c_str() + colon + 1, nullptr, 10))});
        }
        _signaling->BlockingCall([&] { _wanted = std::move(now); });
        negotiate();
    }
    void mute(bool on) {
        _muted = on;
        if (_mic)
            _mic->set_enabled(!on);
    }
    void answer(const std::string &sdp) {
        SdpParseError e;
        auto          d = CreateSessionDescription(SdpType::kAnswer, sdp, &e);
        if (!d || !_pc)
            return say("error answer: " + e.description);
        auto set  = make_ref_counted<OnAnswer>();
        set->then = [this] {
            _busy = false;
            if (std::exchange(_again, false))
                negotiateNow();
        };
        _pc->SetRemoteDescription(set.get(), d.release());
    }
    void close() {
        if (_camera)
            _camera->stop();
        if (_mic)
            _mic->RemoveSink(&_meter);
        if (_pc)
            _pc->Close();
    }

    void OnSignalingChange(PeerConnectionInterface::SignalingState) override {}
    void OnDataChannel(scoped_refptr<DataChannelInterface>) override {}
    void OnIceGatheringChange(PeerConnectionInterface::IceGatheringState s) override {
        if (s == PeerConnectionInterface::kIceGatheringComplete)
            offer();
    }
    // The offer carries the candidates (there is no trickle). One relay will
    // do: the rest may be blocked here and take many seconds to give up.
    void OnIceCandidate(const IceCandidate *) override {
        if (!_waiting) {
            _waiting = true;
            _signaling->PostDelayedTask([this] { offer(); }, TimeDelta::Millis(250));
        }
    }
    void OnConnectionChange(PeerConnectionInterface::PeerConnectionState s) override {
        say(std::string("state ") + stateName(s));
    }

private:
    struct Watch { // a stream msga wants in a slot
        int      slot;
        uint32_t stream;
    };
    struct Seat { // a video section that receives, kept for reuse
        scoped_refptr<RtpTransceiverInterface> tr;
        int                                    slot   = 0; // 0: idle
        uint32_t                               stream = 0;
    };

    // One offer at a time; what changes meanwhile goes into the next.
    void negotiate(bool first = false) {
        _signaling->PostTask([this, first] {
            if (!_pc || (!first && !_started))
                return; // connect() will take it along
            _started = true;
            if (_busy)
                _again = true;
            else
                negotiateNow();
        });
    }
    void negotiateNow() {
        _busy = true;
        applyCamera();
        applyWatch();
        auto offer  = make_ref_counted<OnSdp>();
        offer->then = [this](SessionDescriptionInterface *d) {
            auto set  = make_ref_counted<OnAnswer>();
            set->then = [this] {
                if (_offered) // the way is known: no candidates to wait for
                    sendOffer();
            };
            _pc->SetLocalDescription(set.get(), d);
        };
        _pc->CreateOffer(offer.get(), {});
    }
    void applyCamera() {
        if (!_sender) {
            if (!_cameraOn)
                return;
            if (_shared) {
                _picture = _factory->CreateVideoTrack(_shared, "screen");
                _picture->set_content_hint(VideoTrackInterface::ContentHint::kText);
            } else {
                _picture = _factory->CreateVideoTrack(_camera, "camera");
            }
            RtpTransceiverInit init;
            init.direction  = RtpTransceiverDirection::kSendOnly;
            init.stream_ids = {"huddle"};
            RtpEncodingParameters e;
            e.max_bitrate_bps =
                (_shared ? huddle::frames::kScreenKbps : huddle::frames::kCameraKbps) * 1000;
            init.send_encodings.push_back(e);
            auto made = _pc->AddTransceiver(_picture, init);
            if (!made.ok())
                return say(std::string("warn camera: ") + made.error().message());
            _sender = made.MoveValue();
            preferVp8(*_sender);
            if (_shared) { // fewer pictures rather than blurred text
                RtpParameters p          = _sender->sender()->GetParameters();
                p.degradation_preference = DegradationPreference::MAINTAIN_RESOLUTION;
                _sender->sender()->SetParameters(p);
            }
        }
        _sender->SetDirectionWithError(
            _cameraOn ? RtpTransceiverDirection::kSendOnly : RtpTransceiverDirection::kInactive
        );
    }
    // What every client of a meeting can read.
    void preferVp8(RtpTransceiverInterface &t) {
        auto all = _factory->GetRtpSenderCapabilities(MediaType::VIDEO).codecs;
        std::stable_partition(all.begin(), all.end(), [](const RtpCodecCapability &c) {
            return c.name == "VP8";
        });
        t.SetCodecPreferences(all);
    }
    void applyWatch() {
        const auto wanted = [&](const Seat &s) {
            return std::any_of(_wanted.begin(), _wanted.end(), [&](const Watch &w) {
                return w.slot == s.slot && w.stream == s.stream;
            });
        };
        for (Seat &s : _seats)
            if (s.slot && !wanted(s)) {
                track(s)->RemoveSink(&_slots[s.slot]);
                _slots[s.slot].got();
                s.slot = 0;
                s.tr->SetDirectionWithError(RtpTransceiverDirection::kInactive);
            }
        for (const Watch &w : _wanted) {
            Seat *seat = nullptr;
            bool  have = false;
            for (Seat &s : _seats) {
                have |= s.slot == w.slot && s.stream == w.stream;
                if (!s.slot && !seat)
                    seat = &s;
            }
            if (have)
                continue;
            if (!seat) {
                RtpTransceiverInit init;
                init.direction = RtpTransceiverDirection::kRecvOnly;
                auto made      = _pc->AddTransceiver(MediaType::VIDEO, init);
                if (!made.ok()) {
                    say(std::string("warn video: ") + made.error().message());
                    continue;
                }
                seat = &_seats.emplace_back(Seat{made.MoveValue()});
            }
            seat->tr->SetDirectionWithError(RtpTransceiverDirection::kRecvOnly);
            seat->slot   = w.slot;
            seat->stream = w.stream;
            track(*seat)->AddOrUpdateSink(&_slots[w.slot], {});
        }
    }
    static VideoTrackInterface *track(const Seat &s) {
        return static_cast<VideoTrackInterface *>(s.tr->receiver()->track().get());
    }
    void sendOffer() {
        if (_shared && !_picked) { // nothing goes out before a screen was picked
            _held = true;
            return;
        }
        std::string sdp, ids;
        _pc->local_description()->ToString(&sdp);
        for (const auto &t : _pc->GetTransceivers()) { // in the order of the sections
            if (t->media_type() != MediaType::VIDEO)
                continue;
            uint32_t id = 0;
            for (const Seat &s : _seats)
                if (s.tr == t && s.slot)
                    id = s.stream;
            ids += (ids.empty() ? "" : ",") + std::to_string(id);
        }
        const bool sending = _sender && _cameraOn;
        say("offer " + encode64(sdp) + (sending ? " 1 " : " 0 ") + (ids.empty() ? "-" : ids));
    }

    void offer() { // the first: on the signaling thread
        if (_offered || !_pc || !_pc->local_description())
            return;
        std::string sdp;
        _pc->local_description()->ToString(&sdp);
        if (sdp.find("typ relay") == std::string::npos)
            return say("error no relay could be reached");
        _offered = true;
        sendOffer();
    }

    Thread                                *_signaling;
    scoped_refptr<PeerConnectionInterface> _pc;
    scoped_refptr<AudioTrackInterface>     _mic;
    Meter                                  _meter;
    bool                                   _muted = false, _waiting = false, _offered = false;
    // The rest on the signaling thread, once connected.
    PeerConnectionFactoryInterface        *_factory = nullptr;
    Slot                                   _slots[huddle::frames::kSlots];
    scoped_refptr<Camera>                  _camera;
    scoped_refptr<SharedScreen>            _shared;
    scoped_refptr<VideoTrackInterface>     _picture;
    scoped_refptr<RtpTransceiverInterface> _sender;
    std::vector<Seat>                      _seats;
    std::vector<Watch>                     _wanted;
    std::atomic<bool>                      _cameraOn{false};
    bool                                   _started = false, _busy = false, _again = false;
    bool                                   _picked = false, _held = false; // a shared screen's
};

void listDevices(AudioDeviceModule &adm) {
    char name[kAdmMaxDeviceNameSize], guid[kAdmMaxGuidSize];
    // Number 0 is PulseAudio's "default" entry, which -1 stands for already.
    for (int i = 1; i < adm.RecordingDevices(); ++i)
        if (!adm.RecordingDeviceName(uint16_t(i), name, guid))
            say("mic " + std::to_string(i) + " " + name);
    for (int i = 1; i < adm.PlayoutDevices(); ++i)
        if (!adm.PlayoutDeviceName(uint16_t(i), name, guid))
            say("speaker " + std::to_string(i) + " " + name);
    Camera::list();
    say("devices-end");
}

// A device can only change while its stream is stopped.
void useMic(AudioDeviceModule &adm, int n) {
    const bool on = adm.Recording();
    adm.StopRecording();
    adm.SetRecordingDevice(uint16_t(std::max(n, 0)));
    if (adm.InitMicrophone() || (on && (adm.InitRecording() || adm.StartRecording())))
        say("warn the microphone could not be opened");
}
void useSpeaker(AudioDeviceModule &adm, int n) {
    const bool on = adm.Playing();
    adm.StopPlayout();
    adm.SetPlayoutDevice(uint16_t(std::max(n, 0)));
    if (adm.InitSpeaker() || (on && (adm.InitPlayout() || adm.StartPlayout())))
        say("warn the speakers could not be opened");
}

} // namespace

int main(int argc, char **argv) {
    const bool       silent = argc > 1 && !std::strcmp(argv[1], "--silent");
    static StderrLog log;
    if (std::getenv("MSGA_HUDDLE_LOG"))
        LogMessage::AddLogToStream(&log, LS_INFO);
    InitializeSSL();
    auto network = Thread::CreateWithSocketServer(), signaling = Thread::Create();
    network->Start();
    signaling->Start();

    PeerConnectionFactoryDependencies d;
    d.network_thread   = network.get();
    d.signaling_thread = signaling.get();
    d.env              = CreateEnvironment();
    scoped_refptr<AudioDeviceModule> adm;
    if (!silent && !std::getenv("MSGA_HUDDLE_SILENT")) {
        adm = CreateAudioDeviceModule(*d.env, AudioDeviceModule::kLinuxPulseAudio);
        if (!adm || adm->Init()) {
            say("warn no sound server");
            adm = nullptr;
        }
    }
    const bool real = adm != nullptr;
    if (!real)
        adm = make_ref_counted<SilentDevice>();
    d.adm                      = adm;
    d.audio_processing_builder = std::make_unique<BuiltinAudioProcessingBuilder>();
    d.audio_encoder_factory    = CreateBuiltinAudioEncoderFactory();
    d.audio_decoder_factory    = CreateBuiltinAudioDecoderFactory();
    d.video_encoder_factory    = CreateBuiltinVideoEncoderFactory();
    d.video_decoder_factory    = CreateBuiltinVideoDecoderFactory();
    EnableMedia(d);
    auto factory = CreateModularPeerConnectionFactory(std::move(d));
    if (!factory) {
        say("error the call engine could not start");
        return 1;
    }
    void *memory =
        ::mmap(nullptr, huddle::frames::kBytes, PROT_READ | PROT_WRITE, MAP_SHARED, 3, 0);
    Call call(signaling.get(), memory == MAP_FAILED ? nullptr : static_cast<uint32_t *>(memory));
    if (real)
        listDevices(*adm);

    char  *buf = nullptr;
    size_t cap = 0;
    for (ssize_t n; (n = ::getline(&buf, &cap, stdin)) > 0;) {
        std::string_view line(buf, size_t(n));
        if (line.ends_with('\n'))
            line.remove_suffix(1);
        const size_t      space = line.find(' ');
        const auto        word  = line.substr(0, space);
        const std::string arg(space == line.npos ? "" : line.substr(space + 1));
        if (word == "user")
            call.relay.username = arg;
        else if (word == "pass")
            call.relay.password = arg;
        else if (word == "uri")
            call.relay.urls.push_back(arg);
        else if (word == "go")
            call.connect(*factory);
        else if (word == "answer")
            call.answer(decode64(arg));
        else if (word == "mute")
            call.mute(arg == "1");
        else if (word == "mic" && real)
            useMic(*adm, std::atoi(arg.c_str()));
        else if (word == "speaker" && real)
            useSpeaker(*adm, std::atoi(arg.c_str()));
        else if (word == "devices" && real)
            listDevices(*adm);
        else if (word == "camera")
            call.camera(arg == "off" ? -2 : std::atoi(arg.c_str()));
        else if (word == "screen")
            call.screen();
        else if (word == "watch")
            call.watch(arg);
        else if (word == "size" || word == "got") {
            int slot = -1, w = 0, h = 0;
            std::sscanf(arg.c_str(), "%d %d %d", &slot, &w, &h);
            if (Slot *s = call.slot(slot))
                word == "got" ? s->got() : s->size(w, h);
        } else if (word == "quit")
            break;
    }
    call.close();
    _exit(0); // the threads go with the process
}

// Only WebRTC's typing detection asks for X11; without a display it is off.
extern "C" {
void *XOpenDisplay(const char *) {
    return nullptr;
}
int XCloseDisplay(void *) {
    return 0;
}
int XQueryKeymap(void *, char *) {
    return 0;
}
}
