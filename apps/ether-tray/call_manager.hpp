#pragma once

// Native WebRTC calls: a mesh of libdatachannel peer connections, Opus voice
// and VP8 video over Qt Multimedia capture, and signaling sealed under the
// conversation's era (ether-call AAD) relayed blind by the server. All Qt
// media, UI and RTP decode run on the GUI thread; every libdatachannel
// callback marshals in through queued invocations. Calls are ephemeral —
// nothing persists.

#include <QElapsedTimer>
#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <ether/client/api.hpp>
#include <rtc/common.hpp>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class CallRingPopup;
class CallView;
class ChatDialog;
class QAudioSink;
class QAudioSource;
class QCamera;
class QIODevice;
class QMediaCaptureSession;
class QScreenCapture;
class QVideoSink;
class QWindowCapture;

struct ShareChoice;

namespace rtc {
class Track;
class RtpPacketizationConfig;
class PeerConnection;
} // namespace rtc

namespace ether_call {
class OpusCodec;
class Vp8Decoder;
class Vp8Encoder;
} // namespace ether_call

class CallManager : public QObject {
    Q_OBJECT

  public:
    explicit CallManager(std::unique_ptr<ether::client::api_client> api, QObject* parent = nullptr);
    ~CallManager() override;

    // Era keys and rosters live in the chat dialog (created lazily).
    void set_dialog(ChatDialog* dialog);
    // Whether the live call belongs to this conversation — the chat pane
    // shows the call stage only for it, other chats stay conversational.
    bool in_conversation(const std::string& cid) const {
        return state_ != State::Idle && cid_ == cid;
    }
    // One events-socket call envelope: {"call": {cid, from, blob, iv}}.
    void on_frame(const QJsonObject& envelope);
    // The chat dialog's header button. Calls ring as voice: the camera and
    // screen share engage from the stage and renegotiate their m-line in.
    void start(const std::string& cid);
    // One exit path for the stage's hang-up button, the ring popup's
    // decline, and closing the chat window mid-call. No-op when idle.
    void hangup();

  private:
    enum class State { Idle, RingingOut, RingingIn, Active };

    struct Peer {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> audio_track; // bidirectional send+receive
        std::shared_ptr<rtc::Track> video_track; // primary video (sends)
        std::shared_ptr<rtc::RtpPacketizationConfig> audio_config;
        std::shared_ptr<rtc::RtpPacketizationConfig> video_config;
        // Per-mid decoders: a renegotiated screen share is a second
        // video m-line whose frames must not interleave with the camera's.
        std::map<std::string, std::unique_ptr<ether_call::Vp8Decoder>> video_decoders;
        QByteArray jitter;                    // decoded PCM awaiting the mixer
        qint64 tile_shown_ms{-1000};          // decode stays continuous; repaints cap
        std::vector<std::string> pending_ice; // before the remote sdp lands
        bool remote_ready{false};
    };

    void handle_signal(const QJsonObject& signal, const std::string& signal_cid);
    // Explicit ids: the async key fetch outlives the caller's state.
    void send_signal(const QJsonObject& fields, const std::vector<std::string>& to,
                     const std::string& cid, const std::string& call_id);
    // Opens a sealed envelope with any held era of that conversation (the
    // result arrives on the GUI thread; nullopt = locked or corrupt).
    void decrypt(const std::string& cid, const std::string& blob, const std::string& iv,
                 std::function<void(std::optional<std::string>)> done);
    Peer& make_peer(const std::string& peer_id, bool offerer);
    void wire_track(const std::string& peer_id, const std::shared_ptr<rtc::Track>& track,
                    std::uint32_t ssrc);
    void offer_to(const std::string& peer_id);
    void drop_peer(const std::string& peer_id);
    std::vector<std::string> others(const std::string& cid) const;
    std::uint32_t next_ssrc();
    void show_ring(const QString& name);
    void dismiss_ring();
    // The call stage is built per call and handed to the chat dialog; the
    // ring popup exists only while an incoming call rings.
    void ensure_view();
    void ensure_popup();
    // Info line, camera control and placeholder for the live call's kind.
    void set_stage_context();
    // Incoming ring accepted: go active, announce with join; existing members
    // answer with offers.
    void accept_call();
    // A new call generation: async work from any earlier one is discarded.
    void advance_epoch();

    void acquire_media(bool camera);
    void release_media();
    void ensure_camera();
    void send_audio_frame();
    void encode_camera_frame();
    void send_screen_frame();
    void push_video_frame(const std::vector<uint8_t>& vp8);
    // Video rides no m-line on a voice call: this offers one to every
    // audio-only peer (their answer path reciprocates) when the camera or
    // the screen share engages mid-call.
    void ensure_video_mline();
    // The stage's share toggle resolved to a source: open the platform
    // capture, renegotiate video in, and start encoding.
    void begin_share(const ShareChoice& choice);
    void stop_share();
    // Capture backends report failures asynchronously; fall back to the
    // desktop grab when no frame ever arrived, else end the share.
    void on_share_error(const QString& message);
    // The far side keeps the last frame forever without an explicit stop:
    // tell peers when our video goes dark so their tiles blank too.
    void maybe_notify_video_off();
    // RTP decode and playback, on the GUI thread (queued from the tracks).
    void on_remote_audio(const std::string& peer_id, const rtc::binary& packet);
    void on_remote_video(const std::string& peer_id, const std::string& mid,
                         const rtc::binary& frame);
    void teardown();

    std::unique_ptr<ether::client::api_client> api_;
    ChatDialog* dialog_{nullptr};
    std::string me_id_;

    State state_{State::Idle};
    std::uint64_t epoch_{0}; // async results from older calls are discarded
    std::string cid_;
    std::string call_id_;
    std::string caller_;           // who an incoming ring came from (declines answer them)
    QSet<std::string> busy_peers_; // ring-out: callees that answered busy
    QString media_{QStringLiteral("audio")};
    QSet<QString> seen_;
    long seq_{0};
    std::map<std::string, Peer> peers_;
    std::atomic<std::uint32_t> ssrc_{0x45544843}; // onTrack runs off the GUI thread
    QTimer ring_timer_;

    CallView* view_{nullptr};
    CallRingPopup* popup_{nullptr};
    QTimer audio_timer_;
    QTimer camera_timer_;
    QTimer screen_timer_;
    QElapsedTimer video_clock_; // one wall-clock RTP timeline per call
    QAudioSource* audio_source_{nullptr};
    QIODevice* audio_io_{nullptr};
    QAudioSink* audio_sink_{nullptr};
    QIODevice* audio_play_io_{nullptr};
    QByteArray mic_carry_; // partial capture frames awaiting their rest
    QByteArray play_fifo_; // decoded remote frames awaiting paced playback
    bool play_started_{false};
    int frame_peak_{0};
    QCamera* camera_{nullptr};
    QMediaCaptureSession* session_{nullptr};
    QVideoSink* video_sink_{nullptr};
    QImage camera_frame_;
    int preview_counter_{0};
    bool logged_audio_send_{false}; // one stderr line per call, per direction
    bool logged_audio_recv_{false};
    bool logged_camera_frame_{false};
    bool logged_video_send_{false};
    bool logged_video_recv_{false};
    int video_frames_sent_{0};
    bool logged_mic_{false};
    int mic_silent_reads_{0};
    int audio_frames_sent_{0};
    bool mic_muted_{false};
    bool camera_off_{false};
    std::unique_ptr<ether_call::OpusCodec> audio_codec_;
    std::unique_ptr<ether_call::Vp8Encoder> camera_encoder_;
    std::unique_ptr<ether_call::Vp8Encoder> screen_encoder_;
    int camera_encoder_width_{0};
    int camera_encoder_height_{0};
    int screen_encoder_width_{0};
    int screen_encoder_height_{0};
    bool screen_sharing_{false};
    // The platform share capture: one session, the chosen source attached
    // per share. A backend that errors before its first frame demotes to
    // desktop grabbing (QScreen::grabWindow), which covers bare X11.
    QScreenCapture* screen_capture_{nullptr};
    QWindowCapture* window_capture_{nullptr};
    QMediaCaptureSession* share_session_{nullptr};
    QVideoSink* share_sink_{nullptr};
    QImage screen_frame_;
    bool share_frame_seen_{false};
    bool share_fallback_{false};
    bool screen_picker_open_{false};
};
