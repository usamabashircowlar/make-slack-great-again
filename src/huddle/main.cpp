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
//        quit          (or the end of stdin)
//   out  mic N NAME | speaker N NAME | devices-end
//        offer B64
//        state new|connecting|connected|disconnected|failed|closed
//        level N       my microphone, 0..100, while it changes
//        error TEXT    the call can't go on
//        warn TEXT
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>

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
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "modules/audio_device/include/audio_device_default.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/thread.h"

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

class Call : public PeerConnectionObserver {
public:
    explicit Call(Thread *signaling) : _signaling(signaling) {}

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
        AudioOptions o;
        o.echo_cancellation = o.noise_suppression = o.auto_gain_control = o.highpass_filter = true;
        _mic = factory.CreateAudioTrack("mic", factory.CreateAudioSource(o).get());
        _mic->set_enabled(!_muted);
        _mic->AddSink(&_meter);
        _pc->AddTrack(_mic, {"huddle"});
        auto offer  = make_ref_counted<OnSdp>();
        offer->then = [this](SessionDescriptionInterface *d) {
            _pc->SetLocalDescription(make_ref_counted<OnSet>().get(), d);
        };
        _pc->CreateOffer(offer.get(), {});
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
        _pc->SetRemoteDescription(make_ref_counted<OnSet>().get(), d.release());
    }
    void close() {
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
    void offer() { // on the signaling thread
        if (_offered || !_pc || !_pc->local_description())
            return;
        std::string sdp;
        _pc->local_description()->ToString(&sdp);
        if (sdp.find("typ relay") == std::string::npos)
            return say("error no relay could be reached");
        _offered = true;
        say("offer " + encode64(sdp));
    }

    Thread                                *_signaling;
    scoped_refptr<PeerConnectionInterface> _pc;
    scoped_refptr<AudioTrackInterface>     _mic;
    Meter                                  _meter;
    bool                                   _muted = false, _waiting = false, _offered = false;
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

int main() {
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
    if (!std::getenv("MSGA_HUDDLE_SILENT")) {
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
    Call call(signaling.get());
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
        else if (word == "quit")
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
