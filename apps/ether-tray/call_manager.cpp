#include "call_manager.hpp"

#include <QAudioDevice>
#include <QAudioSink>
#include <QAudioSource>
#include <QCamera>
#include <QDateTime>
#include <QDebug>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QMessageBox>
#include <QScreen>
#include <QScreenCapture>
#include <QTimer>
#include <QToolTip>
#include <QVideoFrame>
#include <QVideoSink>
#include <QWindowCapture>

#include <rtc/configuration.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/rtpdepacketizer.hpp>
#include <rtc/rtppacketizationconfig.hpp>
#include <rtc/rtppacketizer.hpp>
#include <rtc/track.hpp>

#include <ether/client/chat_crypto.hpp>

#include <algorithm>
#include <cstdlib>

#ifdef Q_OS_MACOS
#include <CoreGraphics/CoreGraphics.h>
#endif

#include "audio_codec.hpp"
#include "call_ring_popup.hpp"
#include "call_view.hpp"
#include "chat_dialog.hpp"
#include "share_picker.hpp"
#include "video_codec.hpp"
#include "vp8_rtp.hpp"

namespace {

QUuid signal_id() {
    return QUuid::createUuid();
}

// rtc's packetization-config construction instantiates std templates MSVC
// nags about internally (C4242 conversions inside <xutility>); one wrapper
// keeps that vendored-header noise out of every call site.
std::shared_ptr<rtc::RtpPacketizationConfig> make_rtp_config(std::uint32_t ssrc, const char* cname,
                                                             int payload, int clockrate) {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4242)
#endif
    return std::make_shared<rtc::RtpPacketizationConfig>(ssrc, cname, payload, clockrate);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
}

} // namespace

CallManager::CallManager(std::unique_ptr<ether::client::api_client> api, QObject* parent)
    : QObject{parent}, api_{std::move(api)} {
    try {
        me_id_ = api_->me_id();
    } catch (const std::exception&) {
        me_id_.clear(); // the server may be down; sends will fail loudly
    }
    // One wiring for the manager's lifetime: Qt never dedupes connections.
    connect(&ring_timer_, &QTimer::timeout, this, [this] {
        if (state_ == State::RingingOut) {
            send_signal({{"t", "cancel"}}, others(cid_), cid_, call_id_);
            teardown();
        } else if (state_ == State::RingingIn) {
            dismiss_ring();
            state_ = State::Idle;
            caller_.clear();
        }
    });
    connect(&audio_timer_, &QTimer::timeout, this, &CallManager::send_audio_frame);
    connect(&camera_timer_, &QTimer::timeout, this, &CallManager::encode_camera_frame);
    connect(&screen_timer_, &QTimer::timeout, this, &CallManager::send_screen_frame);
}

CallManager::~CallManager() {
    for (auto& [id, peer] : peers_) {
        peer.pc->resetCallbacks();
        peer.pc->close();
    }
    peers_.clear();
}

void CallManager::set_dialog(ChatDialog* dialog) {
    dialog_ = dialog;
}

std::uint32_t CallManager::next_ssrc() {
    return ssrc_ += 0x9e3779b9U;
}

// ---- signaling ----------------------------------------------------------------

void CallManager::decrypt(const std::string& cid, const std::string& blob, const std::string& iv,
                          std::function<void(std::optional<std::string>)> done) {
    if (dialog_ == nullptr) {
        done(std::nullopt);
        return;
    }
    dialog_->fetch_keys_for(cid, [cid, blob, iv, done = std::move(done)](
                                     const std::map<int, std::vector<std::byte>>& eras) {
        for (auto era = eras.rbegin(); era != eras.rend(); ++era) {
            try {
                const auto plain = ether::client::open_call_bytes(era->second, cid, blob, iv);
                done(std::string{reinterpret_cast<const char*>(plain.data()), plain.size()});
                return;
            } catch (const std::exception&) {
            }
        }
        done(std::nullopt); // no held era opens it: locked chat or corrupt
    });
}

void CallManager::send_signal(const QJsonObject& fields, const std::vector<std::string>& to,
                              const std::string& cid, const std::string& call_id) {
    if (dialog_ == nullptr || to.empty() || cid.empty()) {
        return;
    }
    if (me_id_.empty()) {
        try {
            me_id_ = api_->me_id(); // first boot raced the server: retry once
        } catch (const std::exception&) {
            return;
        }
    }
    QJsonObject payload{{"v", 1},
                        {"sid", signal_id().toString(QUuid::WithoutBraces)},
                        {"call", QString::fromStdString(call_id)},
                        {"from", QString::fromStdString(me_id_)},
                        {"n", static_cast<int>(++seq_)},
                        {"iat", static_cast<qint64>(QDateTime::currentSecsSinceEpoch())}};
    for (auto it = fields.begin(); it != fields.end(); it += 1) {
        payload.insert(it.key(), it.value());
    }
    const QByteArray text = QJsonDocument{payload}.toJson(QJsonDocument::Compact);
    // The key fetch outlives the caller's state: the captured cid is what the
    // envelope seals under and posts to, never whatever cid_ holds later.
    dialog_->fetch_keys_for(cid, [this, cid, text, to, t = fields["t"].toString()](
                                     const std::map<int, std::vector<std::byte>>& eras) {
        if (eras.empty()) {
            qWarning() << "call:" << t << "dropped — no era keys for" << cid.c_str()
                       << "(locked chat? unlock the conversation)";
            if (state_ == State::RingingOut) {
                teardown();
                QMessageBox::information(dialog_, tr("Ether call"),
                                         tr("Unlock this chat before calling — its "
                                            "conversation keys are locked."));
            }
            return;
        }
        try {
            const auto* plain = reinterpret_cast<const std::byte*>(text.constData());
            const auto sealed = ether::client::seal_call_bytes(
                eras.rbegin()->second, cid,
                std::vector<std::byte>{plain, plain + static_cast<std::size_t>(text.size())});
            const auto report = api_->post_call_signal(cid, to, sealed.blob, sealed.iv);
            qWarning() << "call:" << t << "sent to" << to.size() << "peers ("
                       << report.delivered.size() << " reached)";
            // A ring nobody could receive must not hang for its full 45 s:
            // honest, immediate feedback instead. Later signal types skip the
            // message — mid-call delivery hiccups are the peer's reconnect.
            if (t == QStringLiteral("ring") && report.delivered.empty() &&
                state_ == State::RingingOut) {
                const QString name =
                    dialog_ != nullptr
                        ? dialog_->conversation_name(cid).value_or(QString::fromStdString(cid))
                        : QString::fromStdString(cid);
                QMessageBox::information(dialog_, tr("Ether call"),
                                         tr("%1 is not available for calls right now.").arg(name));
                teardown();
                return;
            }
        } catch (const std::exception& e) {
            qWarning() << "call:" << t << "post failed:" << e.what();
        }
    });
}

std::vector<std::string> CallManager::others(const std::string& cid) const {
    std::vector<std::string> out;
    if (dialog_ != nullptr) {
        for (const auto& id : dialog_->conversation_members(cid)) {
            if (id != me_id_) {
                out.push_back(id);
            }
        }
    }
    return out;
}

// ---- envelope entry -------------------------------------------------------------

void CallManager::advance_epoch() {
    epoch_ += 1;
}

void CallManager::on_frame(const QJsonObject& envelope) {
    const auto cid = envelope["cid"].toString().toStdString();
    const auto from = envelope["from"].toString().toStdString();
    const auto blob = envelope["blob"].toString().toStdString();
    const auto iv = envelope["iv"].toString().toStdString();
    if (cid.empty() || blob.empty()) {
        return;
    }
    const auto epoch = epoch_;
    decrypt(cid, blob, iv, [this, cid, from, epoch](std::optional<std::string> plain) {
        if (epoch_ != epoch || !plain.has_value() || dialog_ == nullptr) {
            return; // stale generation, locked chat, or unreadable: drop
        }
        const auto signal =
            QJsonDocument::fromJson(QByteArray::fromStdString(plain.value())).object();
        // The server stamps the envelope's from with the authenticated sender;
        // a sealed body naming someone else is forged and dropped.
        if (signal.isEmpty() || signal["from"].toString().toStdString() != from) {
            return;
        }
        handle_signal(signal, cid);
    });
}

void CallManager::handle_signal(const QJsonObject& s, const std::string& signal_cid) {
    const QString sid = s["sid"].toString();
    if (seen_.contains(sid)) {
        return; // fed redelivery duplicates frames; handlers stay idempotent
    }
    seen_.insert(sid);
    if (seen_.size() > 500) {
        seen_.clear();
    }
    // Freshness: a stamped signal older than a minute is a replayed ring or a
    // dead SDP. Old builds send no iat at all — accept those (sid dedupe
    // already catches exact replays) so mixed-version meshes stay working.
    const qint64 iat = s["iat"].toInteger(-1);
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (iat > 0 && (now - iat > 60 || iat - now > 5)) {
        qWarning() << "call: dropped" << s["t"].toString() << "signal — iat" << iat << "vs now"
                   << now << "(stale replay or clock skew > 60s between peers)";
        return;
    }
    if (iat <= 0) {
        qWarning() << "call:" << s["t"].toString() << "signal without iat — old sender build";
    }
    const QString type = s["t"].toString();
    const QString call = s["call"].toString();
    const auto from = s["from"].toString().toStdString();

    if (call != QString::fromStdString(call_id_) || state_ == State::Idle) {
        // A ring starts only from idle; anyone else's ring still gets a busy.
        if (type == "ring") {
            if (state_ == State::Idle) {
                advance_epoch();
                cid_ = signal_cid;
                call_id_ = call.toStdString();
                caller_ = from;
                media_ = s["media"].toString(QStringLiteral("audio"));
                state_ = State::RingingIn;
                const QString name =
                    dialog_ != nullptr
                        ? dialog_->conversation_name(cid_).value_or(QString::fromStdString(cid_))
                        : QString::fromStdString(cid_);
                show_ring(name);
                ring_timer_.start(45000);
            } else {
                send_signal({{"t", "busy"}}, {from}, signal_cid, call.toStdString());
            }
        }
        return;
    }

    if (type == "ring") {
        if (state_ != State::Idle) {
            send_signal({{"t", "busy"}}, {from}, cid_, call_id_);
        }
    } else if (type == "cancel") {
        if (state_ == State::RingingIn) {
            dismiss_ring();
            state_ = State::Idle;
            caller_.clear();
        } else if (state_ == State::RingingOut) {
            teardown();
        }
    } else if (type == "busy") {
        if (state_ == State::RingingOut) {
            // One busy callee does not end a group ring; only when every
            // target has declined does the caller stand down.
            busy_peers_.insert(from);
            if (static_cast<qint64>(others(cid_).size()) > busy_peers_.size()) {
                return;
            }
            ring_timer_.stop();
            const QString name =
                dialog_ != nullptr
                    ? dialog_->conversation_name(cid_).value_or(QString::fromStdString(cid_))
                    : QString{};
            teardown();
            QMessageBox::information(nullptr, tr("Ether call"), tr("%1 is busy.").arg(name));
        }
    } else if (type == "join") {
        // Answered from another client of ours (the hosted web app shares the
        // account): our ring is obsolete — drop it instead of ringing past it.
        if (state_ == State::RingingIn && from == me_id_) {
            dismiss_ring();
            state_ = State::Idle;
            caller_.clear();
            return;
        }
        // The ringing-out caller goes active on the first accept; everyone
        // already active (that caller included) then offers to the newcomer.
        if (state_ == State::RingingOut) {
            ring_timer_.stop();
            busy_peers_.clear();
            state_ = State::Active;
            if (view_ != nullptr) {
                view_->set_status(tr("Connected"));
                view_->start_duration();
            }
        }
        if (state_ == State::Active) {
            offer_to(from);
        }
    } else if (type == "offer") {
        if (state_ != State::Active) {
            return;
        }
        // A failed negotiation — glare from two simultaneous accepts, or a
        // broken peer — sheds this connection instead of the whole process.
        try {
            Peer& peer = peers_.contains(from) ? peers_.at(from) : make_peer(from, false);
            peer.pc->setRemoteDescription(
                rtc::Description(s["sdp"].toString().toStdString(), "offer"));
            peer.remote_ready = true;
            for (const auto& candidate : peer.pending_ice) {
                peer.pc->addRemoteCandidate(rtc::Candidate(candidate, "0"));
            }
            peer.pending_ice.clear();
            peer.pc->setLocalDescription(rtc::Description::Type::Answer);
        } catch (const std::exception& e) {
            qWarning() << "call: answering" << QString::fromStdString(from)
                       << "failed:" << e.what();
            drop_peer(from);
        }
    } else if (type == "answer") {
        if (state_ != State::Active || !peers_.contains(from)) {
            return;
        }
        try {
            Peer& peer = peers_.at(from);
            peer.pc->setRemoteDescription(
                rtc::Description(s["sdp"].toString().toStdString(), "answer"));
            peer.remote_ready = true;
            for (const auto& candidate : peer.pending_ice) {
                peer.pc->addRemoteCandidate(rtc::Candidate(candidate, "0"));
            }
            peer.pending_ice.clear();
        } catch (const std::exception& e) {
            qWarning() << "call: applying answer from" << QString::fromStdString(from)
                       << "failed:" << e.what();
            drop_peer(from);
        }
    } else if (type == "ice") {
        if (state_ != State::Active) {
            return;
        }
        const auto cand = s["cand"].toObject();
        const std::string candidate = cand["candidate"].toString().toStdString();
        if (candidate.empty()) {
            return;
        }
        if (const auto peer = peers_.find(from); peer != peers_.end()) {
            if (peer->second.remote_ready) {
                try {
                    peer->second.pc->addRemoteCandidate(rtc::Candidate(candidate, "0"));
                } catch (const std::exception& e) {
                    // One bad candidate must not kill the peer's media.
                    qWarning() << "call: candidate from" << QString::fromStdString(from)
                               << "rejected:" << e.what();
                }
            } else {
                peer->second.pending_ice.push_back(candidate);
            }
        }
    } else if (type == "video-off") {
        // The sender's camera and share are both off: blank their tiles so
        // the stage returns to its placeholder instead of a frozen frame.
        // Older builds never send this; they simply keep the last frame.
        if (state_ == State::Active && view_ != nullptr && peers_.contains(from)) {
            view_->drop_tiles_prefix(QString::fromStdString(from) + QLatin1Char(':'));
        }
    } else if (type == "leave") {
        if (state_ == State::Active) {
            drop_peer(from);
        } else if (state_ == State::RingingIn) {
            dismiss_ring();
            state_ = State::Idle;
            caller_.clear();
        }
    }
}

// ---- lifecycle ------------------------------------------------------------------

void CallManager::start(const std::string& cid) {
    if (state_ != State::Idle || dialog_ == nullptr) {
        return;
    }
    auto targets = others(cid);
    if (targets.empty()) {
        // Say why instead of swallowing the click like the guards above.
        QMessageBox::information(dialog_, tr("Ether call"), tr("No one to call yet"));
        return;
    }
    cid_ = cid;
    call_id_ = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    media_ = QStringLiteral("audio");
    qWarning() << "call: starting" << media_ << "call in" << cid.c_str() << "with" << targets.size()
               << "targets";
    advance_epoch();
    busy_peers_.clear();
    acquire_media(false); // audio only: camera and share engage from the stage
    camera_off_ = true;
    state_ = State::RingingOut;
    show_ring(dialog_->conversation_name(cid).value_or(QString::fromStdString(cid)));
    send_signal({{"t", "ring"}, {"media", media_}}, targets, cid_, call_id_);
    // send_signal tears down synchronously when the report says every target
    // is offline: don't rearm a timer for a call that no longer exists.
    if (state_ == State::RingingOut) {
        ring_timer_.start(45000);
    }
}

// Accepting goes active immediately and announces with join: existing members
// answer with offers, so the joiner never renegotiates.
void CallManager::accept_call() {
    if (state_ != State::RingingIn) {
        return;
    }
    ring_timer_.stop();
    dismiss_ring();
    advance_epoch();
    busy_peers_.clear();
    acquire_media(media_ == QStringLiteral("video"));
    state_ = State::Active;
    caller_.clear();
    ensure_view();
    set_stage_context();
    // The ring may have been answered with chat closed: surface the window
    // inside the calling conversation (its pane carries the stage).
    if (dialog_ != nullptr) {
        dialog_->present_call(cid_);
    }
    view_->show_incoming(false);
    view_->set_status(tr("Connected"));
    view_->start_duration();
    send_signal({{"t", "join"}}, others(cid_), cid_, call_id_);
}

void CallManager::ensure_view() {
    if (view_ != nullptr) {
        return;
    }
    view_ = new CallView;
    connect(view_, &CallView::hangup_requested, this, &CallManager::hangup);
    connect(view_, &CallView::accept_requested, this, &CallManager::accept_call);
    connect(view_, &QObject::destroyed, this, [this] { view_ = nullptr; });
    view_->mic_toggled = [this](bool on) { mic_muted_ = on; };
    view_->camera_toggled = [this](bool on) {
        // on = camera live, matching the button's lit state. Camera and
        // share are exclusive: whichever engages second yields.
        camera_off_ = !on;
        if (!on) {
            if (!screen_sharing_ && view_ != nullptr) {
                view_->drop_tile(QStringLiteral("self"));
            }
            maybe_notify_video_off();
            return;
        }
        if (screen_sharing_) {
            view_->set_screen_on(false); // fires stop_share through the toggle
        }
        // First engagement on a voice call: acquire the camera, then give
        // every audio-only peer a video m-line to receive it on. A machine
        // without a camera stays voice-only (ensure_camera flips the flag).
        if (camera_ == nullptr) {
            ensure_camera();
        }
        if (camera_ != nullptr) {
            ensure_video_mline();
            set_stage_context(); // the info line flips to "video call"
        } else if (view_ != nullptr) {
            view_->set_camera_on(false); // no camera: snap the toggle back
        }
    };
    view_->screen_toggled = [this](bool on) {
        if (on) {
            if (screen_sharing_ || screen_picker_open_) {
                return;
            }
            // A live camera yields to the share (one outbound video each).
            camera_off_ = true;
            view_->set_camera_on(false); // fires camera_toggled(false)
#ifdef Q_OS_LINUX
            // The portal is the source picker on Linux: its own dialog lists
            // monitors and windows, so a Qt picker here would ask twice.
            ShareChoice choice;
            choice.is_screen = true;
            choice.screen = QGuiApplication::primaryScreen();
            begin_share(choice);
#else
            screen_picker_open_ = true;
            const auto choice = SharePicker::pick(view_);
            screen_picker_open_ = false;
            if (!choice.has_value()) {
                view_->set_screen_on(false); // revert; stop_share is a no-op here
                return;
            }
            begin_share(*choice);
#endif
        } else {
            stop_share();
        }
    };
    if (dialog_ != nullptr) {
        dialog_->attach_call_view(view_);
    }
}

// The stage's context line, camera control and placeholder from the live
// call's kind; shared by the outgoing ring and an accepted incoming one.
void CallManager::set_stage_context() {
    if (view_ == nullptr) {
        return;
    }
    const QString name =
        dialog_ != nullptr ? dialog_->conversation_name(cid_).value_or(QString::fromStdString(cid_))
                           : QString::fromStdString(cid_);
    const QString kind = media_ == QStringLiteral("video") ? tr("video") : tr("voice");
    view_->set_info(tr("%1 · %2 call · E2E encrypted").arg(name, kind));
    view_->set_camera_on(!camera_off_);
    view_->set_placeholder(media_ == QStringLiteral("video") ? tr("Waiting for video…")
                                                             : tr("Voice call"));
}

// Calls ring as voice; the camera or screen share turning on mid-call offers
// a video m-line to every peer still on audio-only (their answer path
// reciprocates, and their track arrives via onTrack).
void CallManager::ensure_video_mline() {
    media_ = QStringLiteral("video");
    std::vector<std::string> audio_only;
    for (const auto& [id, peer] : peers_) {
        if (peer.video_track == nullptr) {
            audio_only.push_back(id);
        }
    }
    for (const auto& id : audio_only) {
        offer_to(id);
    }
}

void CallManager::begin_share(const ShareChoice& choice) {
#ifdef Q_OS_MACOS
    // Screen recording is a TCC grant, not a runtime prompt: preflight, ask
    // once, and point at System Settings when it stays off.
    if (!CGPreflightScreenCaptureAccess()) {
        CGRequestScreenCaptureAccess();
        if (!CGPreflightScreenCaptureAccess()) {
            QMessageBox::information(
                dialog_, tr("Ether call"),
                tr("Screen sharing needs Screen Recording permission — grant it "
                   "to Ether in System Settings → Privacy & Security, then try "
                   "again."));
            view_->set_screen_on(false);
            return;
        }
    }
#endif
    if (share_sink_ == nullptr) {
        share_sink_ = new QVideoSink(this);
        share_session_ = new QMediaCaptureSession(this);
        share_session_->setVideoSink(share_sink_);
        connect(share_sink_, &QVideoSink::videoFrameChanged, this,
                [this](const QVideoFrame& frame) {
                    if (!frame.isValid()) {
                        return;
                    }
                    const QImage image = frame.toImage();
                    if (image.isNull()) {
                        return;
                    }
                    if (!share_frame_seen_) {
                        share_frame_seen_ = true;
                        qWarning()
                            << "call: first share frame" << image.width() << "x" << image.height();
                    }
                    screen_frame_ = image.convertToFormat(QImage::Format_RGBA8888);
                });
    }
    if (choice.is_screen) {
        if (screen_capture_ == nullptr) {
            screen_capture_ = new QScreenCapture(this);
            connect(
                screen_capture_, &QScreenCapture::errorOccurred, this,
                [this](QScreenCapture::Error, const QString& message) { on_share_error(message); });
        }
        share_session_->setScreenCapture(screen_capture_);
        share_session_->setWindowCapture(nullptr);
        screen_capture_->setScreen(choice.screen != nullptr ? choice.screen
                                                            : QGuiApplication::primaryScreen());
        screen_capture_->start();
    } else {
        if (window_capture_ == nullptr) {
            window_capture_ = new QWindowCapture(this);
            connect(
                window_capture_, &QWindowCapture::errorOccurred, this,
                [this](QWindowCapture::Error, const QString& message) { on_share_error(message); });
        }
        share_session_->setWindowCapture(window_capture_);
        share_session_->setScreenCapture(nullptr);
        window_capture_->setWindow(choice.window);
        window_capture_->start();
    }
    screen_sharing_ = true;
    qWarning() << "call: share started on" << (choice.is_screen ? "screen" : "window");
    // Audio-only peers still need the m-line; peers that have one (from a
    // camera already engaged) receive the share on it as a resolution jump.
    ensure_video_mline();
    screen_timer_.start(100); // ~10 fps encoded share
}

void CallManager::stop_share() {
    if (!screen_sharing_ && screen_capture_ == nullptr && window_capture_ == nullptr) {
        return; // the picker cancel's revert: nothing was ever running
    }
    if (screen_capture_ != nullptr) {
        screen_capture_->stop();
        share_session_->setScreenCapture(nullptr);
    }
    if (window_capture_ != nullptr) {
        window_capture_->stop();
        share_session_->setWindowCapture(nullptr);
    }
    screen_sharing_ = false;
    screen_timer_.stop();
    screen_encoder_.reset();
    camera_encoder_.reset(); // the camera resumes on a fresh keyframe
    screen_frame_ = QImage();
    share_frame_seen_ = false;
    share_fallback_ = false;
    // The strip tile showed the share; without a camera still running,
    // nothing feeds it anymore.
    if (view_ != nullptr && (camera_ == nullptr || camera_off_)) {
        view_->drop_tile(QStringLiteral("self"));
    }
    maybe_notify_video_off();
}

// Video went from sending to dark: peers would otherwise freeze on the last
// decoded frame — nothing in RTP says "stream stopped".
void CallManager::maybe_notify_video_off() {
    if (state_ != State::Active) {
        return;
    }
    const bool sending = screen_sharing_ || (!camera_off_ && camera_ != nullptr);
    if (!sending) {
        send_signal({{"t", "video-off"}}, others(cid_), cid_, call_id_);
    }
}

void CallManager::on_share_error(const QString& message) {
    qWarning() << "call: share capture failed:" << message;
    // One cause dominates: the platform backend (portal, DXGI,
    // ScreenCaptureKit) refused before producing a frame. The old desktop
    // grab covers bare X11, where no portal is running to capture through.
    if (!share_frame_seen_) {
        if (screen_capture_ != nullptr) {
            screen_capture_->stop();
            share_session_->setScreenCapture(nullptr);
        }
        if (window_capture_ != nullptr) {
            window_capture_->stop();
            share_session_->setWindowCapture(nullptr);
        }
        share_fallback_ = true;
        if (view_ != nullptr) {
            view_->set_status(tr("Sharing via the desktop fallback: %1").arg(message));
        }
        return;
    }
    stop_share();
    if (view_ != nullptr) {
        view_->set_status(tr("Screen share stopped: %1").arg(message));
        view_->set_screen_on(false); // fires stop_share again — idempotent
    }
}

void CallManager::ensure_popup() {
    if (popup_ != nullptr) {
        return;
    }
    popup_ = new CallRingPopup; // top-level: rings even with every window closed
    connect(popup_, &CallRingPopup::accept_requested, this, &CallManager::accept_call);
    connect(popup_, &CallRingPopup::decline_requested, this, &CallManager::hangup);
    connect(popup_, &QObject::destroyed, this, [this] { popup_ = nullptr; });
}

// Outgoing rings show the embedded call stage right away (Calling…);
// incoming rings only pop the small corner card — the stage appears once the
// call is joined.
void CallManager::show_ring(const QString& name) {
    const QString kind = media_ == QStringLiteral("video") ? tr("video") : tr("voice");
    if (state_ == State::RingingIn) {
        ensure_popup();
        popup_->set_call(name, tr("%1 call · E2E encrypted").arg(kind));
        popup_->show(); // shown without activation on purpose
        return;
    }
    ensure_view();
    set_stage_context();
    view_->set_status(state_ == State::RingingOut ? tr("Calling…") : tr("Connected"));
    view_->show_incoming(false);
    if (dialog_ != nullptr) {
        dialog_->update_call_pane(); // the stage shows only for this convo
    }
}

void CallManager::dismiss_ring() {
    ring_timer_.stop();
    if (popup_ != nullptr) {
        QToolTip::hideText(); // a hovered popup dies with the ring
        popup_->deleteLater();
        popup_ = nullptr;
    }
}

// One exit path for the stage's hang-up button, the ring popup's decline,
// and closing the chat window mid-call.
void CallManager::hangup() {
    if (state_ == State::Active || state_ == State::RingingOut) {
        send_signal({{"t", "leave"}}, others(cid_), cid_, call_id_);
    } else if (state_ == State::RingingIn) {
        // Declining tells the caller right away instead of ringing them out.
        send_signal({{"t", "busy"}}, {caller_}, cid_, call_id_);
    } else {
        return; // idle: nothing to tear down
    }
    if (state_ == State::RingingIn) {
        dismiss_ring();
        state_ = State::Idle;
        caller_.clear();
        return;
    }
    teardown();
}

void CallManager::teardown() {
    ring_timer_.stop();
    screen_timer_.stop();
    audio_timer_.stop();
    camera_timer_.stop();
    for (auto& [id, peer] : peers_) {
        peer.pc->resetCallbacks();
        peer.pc->close();
    }
    peers_.clear();
    release_media();
    dismiss_ring();
    // The stage is rebuilt per call: drop it and hand the pane back to the
    // open conversation (which was never the caller's stage if they switched
    // away mid-call).
    if (dialog_ != nullptr) {
        dialog_->update_call_pane();
    }
    if (view_ != nullptr) {
        view_->deleteLater();
        view_ = nullptr;
    }
    state_ = State::Idle;
    cid_.clear();
    call_id_.clear();
    caller_.clear();
    busy_peers_.clear();
    // seen_ survives the call: a replayed sealed envelope from the last ring
    // must stay a duplicate until its sid ages out of the 500-deep window.
    seq_ = 0;
}

// ---- peer connections -------------------------------------------------------------

CallManager::Peer& CallManager::make_peer(const std::string& peer_id, bool offerer) {
    rtc::Configuration config; // host candidates only: a LAN call stays direct
    // Hand-driven signaling: auto-negotiation would fight our explicit
    // setLocalDescription calls and throw them off state.
    config.disableAutoNegotiation = true;
    auto pc = std::make_shared<rtc::PeerConnection>(config);
    Peer peer;
    peer.pc = pc;

    // Trickle local SDP/ICE; the captured call id stops a torn-down call's
    // queued callbacks from sending under the next call's ids.
    const auto call_id = call_id_;
    pc->onLocalDescription([this, peer_id, call_id](const rtc::Description& description) {
        QMetaObject::invokeMethod(
            this,
            [this, peer_id, call_id, type = QString::fromStdString(description.typeString()),
             sdp = QString::fromStdString(std::string(description))] {
                if (call_id_ != call_id || state_ == State::Idle || cid_.empty()) {
                    return;
                }
                send_signal({{"t", type}, {"sdp", sdp}}, {peer_id}, cid_, call_id_);
            },
            Qt::QueuedConnection);
    });
    pc->onLocalCandidate([this, peer_id, call_id](const rtc::Candidate& candidate) {
        QMetaObject::invokeMethod(
            this,
            [this, peer_id, call_id, text = QString::fromStdString(std::string(candidate))] {
                if (call_id_ != call_id || state_ == State::Idle || cid_.empty()) {
                    return;
                }
                QJsonObject cand{{"candidate", text}, {"sdpMid", "0"}, {"sdpMLineIndex", 0}};
                send_signal({{"t", "ice"}, {"cand", cand}}, {peer_id}, cid_, call_id_);
            },
            Qt::QueuedConnection);
    });
    pc->onStateChange([this, peer_id](rtc::PeerConnection::State state) {
        if (state == rtc::PeerConnection::State::Connected) {
            qWarning() << "call: peer" << QString::fromStdString(peer_id) << "connected";
        } else if (state == rtc::PeerConnection::State::Failed ||
                   state == rtc::PeerConnection::State::Closed) {
            QMetaObject::invokeMethod(
                this,
                [this, peer_id, state] {
                    qWarning() << "call: peer" << QString::fromStdString(peer_id)
                               << (state == rtc::PeerConnection::State::Failed ? "failed"
                                                                               : "closed");
                    drop_peer(peer_id);
                },
                Qt::QueuedConnection);
        }
    });
    pc->onTrack([this, peer_id, call_id](std::shared_ptr<rtc::Track> track) {
        // On the rtc thread, before the answer: reciprocate() strips SSRCs
        // and multi-m-line dispatch drops undeclared ones — declare ours.
        auto desc = track->description();
        const auto ssrc = next_ssrc();
        desc.addSSRC(ssrc, "ether");
        track->setDescription(std::move(desc));
        QMetaObject::invokeMethod(
            this,
            [this, peer_id, call_id, track, ssrc] {
                if (call_id_ != call_id || state_ == State::Idle) {
                    return; // a ghost track from a torn-down call wires nothing
                }
                wire_track(peer_id, track, ssrc);
            },
            Qt::QueuedConnection);
    });

    if (offerer) {
        rtc::Description::Audio audio_desc("audio", rtc::Description::Direction::SendRecv);
        audio_desc.addOpusCodec(111);
        // With >1 m-line, RTP dispatch is strictly by declared SSRC.
        const auto audio_ssrc = next_ssrc();
        audio_desc.addSSRC(audio_ssrc, "ether");
        peer.audio_track = pc->addTrack(audio_desc);
        peer.audio_config = make_rtp_config(audio_ssrc, "ether", 111, ether_call::kSampleRate);
        auto audio_packetizer = std::make_shared<rtc::OpusRtpPacketizer>(peer.audio_config);
        // Incoming deepest-first: RTCP swallowed, then headers stripped.
        auto audio_depacketizer = std::make_shared<rtc::RtpDepacketizer>(ether_call::kSampleRate);
        audio_packetizer->addToChain(audio_depacketizer);
        audio_depacketizer->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        peer.audio_track->setMediaHandler(audio_packetizer);
        // The depacketizer stamps FrameInfo on every frame: receive via
        // onFrame — onMessage silently drops stamped frames.
        peer.audio_track->onFrame([this, peer_id](rtc::binary payload, const rtc::FrameInfo&) {
            QMetaObject::invokeMethod(
                this,
                [this, peer_id, payload = std::move(payload)] {
                    on_remote_audio(peer_id, payload);
                },
                Qt::QueuedConnection);
        });
        if (media_ == QStringLiteral("video")) {
            rtc::Description::Video video_desc("video", rtc::Description::Direction::SendRecv);
            video_desc.addVP8Codec(96);
            const auto video_ssrc = next_ssrc();
            video_desc.addSSRC(video_ssrc, "ether");
            peer.video_track = pc->addTrack(video_desc);
            peer.video_config = make_rtp_config(video_ssrc, "ether", 96, 90000);
            peer.video_track->setMediaHandler(
                std::make_shared<ether_call::Vp8RtpHandler>(peer.video_config));
            peer.video_track->onMessage(
                [this, peer_id](rtc::message_variant data) {
                    if (std::holds_alternative<rtc::binary>(data)) {
                        auto frame = std::move(std::get<rtc::binary>(data));
                        QMetaObject::invokeMethod(
                            this,
                            [this, peer_id, frame = std::move(frame)] {
                                on_remote_video(peer_id, "video", frame);
                            },
                            Qt::QueuedConnection);
                    }
                },
                nullptr);
        }
    }
    peers_.emplace(peer_id, std::move(peer));
    return peers_.at(peer_id);
}

// Answerer-side tracks arrive inside the offer; the declared SSRC is ours.
void CallManager::wire_track(const std::string& peer_id, const std::shared_ptr<rtc::Track>& track,
                             std::uint32_t ssrc) {
    Peer& peer = peers_.contains(peer_id) ? peers_.at(peer_id) : make_peer(peer_id, false);
    const std::string kind = track->description().type();
    if (kind == "audio") {
        peer.audio_track = track;
        peer.audio_config = make_rtp_config(ssrc, "ether", 111, ether_call::kSampleRate);
        auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(peer.audio_config);
        auto depacketizer = std::make_shared<rtc::RtpDepacketizer>(ether_call::kSampleRate);
        packetizer->addToChain(depacketizer);
        depacketizer->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
        track->setMediaHandler(packetizer);
        // Depacketizer stamps FrameInfo: onFrame, never onMessage.
        track->onFrame([this, peer_id](rtc::binary payload, const rtc::FrameInfo&) {
            QMetaObject::invokeMethod(
                this,
                [this, peer_id, payload = std::move(payload)] {
                    on_remote_audio(peer_id, payload);
                },
                Qt::QueuedConnection);
        });
    } else if (kind == "video") {
        // First video m-line sends; later ones (web screen share) decode
        // only, each with its own decoder.
        const auto mid = track->description().mid();
        const bool primary = peer.video_track == nullptr;
        peer.video_decoders[mid] = std::make_unique<ether_call::Vp8Decoder>();
        auto config = make_rtp_config(ssrc, "ether", 96, 90000);
        track->setMediaHandler(std::make_shared<ether_call::Vp8RtpHandler>(config));
        track->onMessage(
            [this, peer_id, mid](rtc::message_variant data) {
                if (std::holds_alternative<rtc::binary>(data)) {
                    auto frame = std::move(std::get<rtc::binary>(data));
                    QMetaObject::invokeMethod(
                        this,
                        [this, peer_id, mid, frame = std::move(frame)] {
                            on_remote_video(peer_id, mid, frame);
                        },
                        Qt::QueuedConnection);
                }
            },
            nullptr);
        if (primary) {
            peer.video_track = track;
            peer.video_config = std::move(config);
        }
    }
}

void CallManager::offer_to(const std::string& peer_id) {
    Peer& peer = peers_.contains(peer_id) ? peers_.at(peer_id) : make_peer(peer_id, true);
    // Video rides the m-line negotiated at call setup when present; a voice
    // call sharing its screen later gains it through this same path.
    if (peer.video_track == nullptr && media_ == QStringLiteral("video")) {
        rtc::Description::Video video_desc("video", rtc::Description::Direction::SendRecv);
        video_desc.addVP8Codec(96);
        const auto video_ssrc = next_ssrc();
        video_desc.addSSRC(video_ssrc, "ether");
        peer.video_track = peer.pc->addTrack(video_desc);
        peer.video_config = make_rtp_config(video_ssrc, "ether", 96, 90000);
        peer.video_track->setMediaHandler(
            std::make_shared<ether_call::Vp8RtpHandler>(peer.video_config));
        peer.video_track->onMessage(
            [this, peer_id](rtc::message_variant data) {
                if (std::holds_alternative<rtc::binary>(data)) {
                    auto frame = std::move(std::get<rtc::binary>(data));
                    QMetaObject::invokeMethod(
                        this,
                        [this, peer_id, frame = std::move(frame)] {
                            on_remote_video(peer_id, "video", frame);
                        },
                        Qt::QueuedConnection);
                }
            },
            nullptr);
    }
    try {
        peer.pc->setLocalDescription(rtc::Description::Type::Offer);
    } catch (const std::exception& e) {
        qWarning() << "call: offering to" << QString::fromStdString(peer_id)
                   << "failed:" << e.what();
        drop_peer(peer_id); // failed negotiation: shed the peer, not the process
    }
}

void CallManager::drop_peer(const std::string& peer_id) {
    const auto peer = peers_.find(peer_id);
    if (peer == peers_.end()) {
        return;
    }
    peer->second.pc->resetCallbacks();
    peer->second.pc->close();
    peers_.erase(peer);
    if (view_ != nullptr) {
        // A peer can own several tiles (camera mid plus a renegotiated screen
        // share mid): drop by prefix, not exact id.
        view_->drop_tiles_prefix(QString::fromStdString(peer_id) + QLatin1Char(':'));
    }
    if (peers_.empty() && state_ == State::Active) {
        // Everyone left: the call ends by itself.
        teardown();
    }
}

// ---- media ------------------------------------------------------------------------

void CallManager::acquire_media(bool camera) {
    QAudioFormat format;
    format.setSampleRate(ether_call::kSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    audio_source_ = new QAudioSource(QMediaDevices::defaultAudioInput(), format, this);
    audio_io_ = audio_source_->start();
    // Playback opens stereo: mono streams come out of one ear on stacks
    // that pass mono through without upmixing, so duplicate on our side.
    QAudioFormat play_format = format;
    play_format.setChannelCount(2);
    audio_sink_ = new QAudioSink(QMediaDevices::defaultAudioOutput(), play_format, this);
    audio_play_io_ = audio_sink_->start();
    audio_codec_ = std::make_unique<ether_call::OpusCodec>();
    video_clock_.start();
    audio_timer_.start(ether_call::kFrameMs);
    if (camera) {
        ensure_camera();
    }
}

void CallManager::ensure_camera() {
    const QCameraDevice device = QMediaDevices::defaultVideoInput();
    if (device.isNull()) {
        camera_off_ = true; // audio-only call on a machine without a camera
        return;
    }
    camera_ = new QCamera(device, this);
    // Cap the encode cost: camera defaults can be 4K, and VP8 runs on the
    // GUI thread. First format at or under 720p that still moves wins.
    for (const QCameraFormat& format : device.videoFormats()) {
        if (format.resolution().width() <= 1280 && format.resolution().height() <= 720 &&
            format.maxFrameRate() >= 24.0F) {
            camera_->setCameraFormat(format);
            break;
        }
    }
    connect(camera_, &QCamera::errorOccurred, this, [this](QCamera::Error, const QString& message) {
        qWarning() << "call: camera error:" << message;
        camera_off_ = true; // the encode path stays idle; the call stays voice
        if (view_ != nullptr) {
            view_->set_camera_on(false); // unchecked reads as "camera off"
        }
    });
    session_ = new QMediaCaptureSession(this);
    video_sink_ = new QVideoSink(this);
    session_->setCamera(camera_);
    session_->setVideoSink(video_sink_);
    connect(video_sink_, &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame& frame) {
        if (!frame.isValid()) {
            return;
        }
        const QImage image = frame.toImage();
        if (image.isNull()) {
            return;
        }
        if (!logged_camera_frame_) {
            logged_camera_frame_ = true;
            qWarning() << "call: first camera frame" << image.width() << "x" << image.height();
        }
        camera_frame_ = image.convertToFormat(QImage::Format_RGBA8888);
    });
    camera_timer_.start(33); // ~30 fps of encoded video
    camera_->start();
}

void CallManager::send_audio_frame() {
    if (audio_io_ == nullptr || audio_codec_ == nullptr) {
        return;
    }
    // Carry partial frames across ticks instead of dropping them: every lost
    // remainder drifts the stream and reads as a rhythmic tick on the far end.
    mic_carry_ += audio_io_->readAll();
    if (mic_muted_) {
        mic_carry_.clear(); // fresh audio on unmute, no stale burst
    }
    const auto* pcm = reinterpret_cast<const int16_t*>(mic_carry_.constData());
    const std::size_t samples = static_cast<std::size_t>(mic_carry_.size()) / 2;
    int16_t tick_peak = 0;
    for (std::size_t i = 0; i < samples; i += 1) {
        tick_peak = std::max(tick_peak, static_cast<int16_t>(std::abs(pcm[i])));
    }
    frame_peak_ = std::max(frame_peak_, static_cast<int>(tick_peak));
    // Capture health, once per call: digital silence encodes to tiny frames
    // that arrive on the wire as perfect, inaudible audio.
    if (!logged_mic_ && samples >= ether_call::kFrameSamples) {
        if (tick_peak > 0) {
            logged_mic_ = true;
            qWarning() << "call: mic capture active, peak" << tick_peak;
        } else if (mic_silent_reads_ += 1, mic_silent_reads_ >= 150) { // ~3 s of silence
            logged_mic_ = true;
            qWarning() << "call: mic capture silent after 3s — check OS mic mute/permissions";
        }
    }
    std::size_t offset = 0;
    for (; offset + ether_call::kFrameSamples <= samples; offset += ether_call::kFrameSamples) {
        const auto frame = audio_codec_->encode(pcm + offset);
        if (frame.empty()) {
            continue;
        }
        for (auto& [id, peer] : peers_) {
            if (peer.audio_track == nullptr || peer.audio_config == nullptr ||
                !peer.audio_track->isOpen()) {
                continue; // still negotiating, or already gone
            }
            peer.audio_config->timestamp += ether_call::kFrameSamples;
            try {
                peer.audio_track->send(reinterpret_cast<const std::byte*>(frame.data()),
                                       frame.size());
                audio_frames_sent_ += 1;
                if (!logged_audio_send_) {
                    logged_audio_send_ = true;
                    qWarning() << "call: first audio frame sent," << frame.size() << "bytes";
                } else if (audio_frames_sent_ % 250 == 0) {
                    qWarning() << "call: audio frames sent so far:" << audio_frames_sent_
                               << "capture peak this window:" << frame_peak_;
                    frame_peak_ = 0;
                }
            } catch (const std::exception&) {
                // The open flag lives on libdatachannel threads and can flip
                // between the check and the send when the peer drops.
            }
        }
    }
    if (offset > 0) {
        mic_carry_.remove(0, static_cast<qint64>(offset * 2));
    }
    if (mic_carry_.size() > ether_call::kFrameSamples * 2 * 10) {
        mic_carry_.clear(); // hopelessly behind: skip rather than burst stale audio
    }

    // One mixed frame per tick from each peer's jitter buffer; the
    // prebuffer decouples network jitter from sink pacing.
    if (audio_play_io_ != nullptr) {
        const qint64 mono_bytes = ether_call::kFrameSamples * 2;
        if (!play_started_) {
            bool buffered = false;
            for (const auto& [id, peer] : peers_) {
                if (peer.jitter.size() >= mono_bytes * 3) {
                    buffered = true;
                }
            }
            if (!buffered) {
                return; // ~60 ms of at least one peer before the first write
            }
            play_started_ = true;
        }
        std::vector<std::int32_t> mix(ether_call::kFrameSamples, 0);
        bool audible = false;
        for (auto& [id, peer] : peers_) {
            if (peer.jitter.size() >= mono_bytes) {
                const auto* in = reinterpret_cast<const int16_t*>(peer.jitter.constData());
                for (std::size_t i = 0; i < ether_call::kFrameSamples; i += 1) {
                    mix[i] += in[i];
                }
                peer.jitter.remove(0, mono_bytes);
                audible = true;
            }
            // Bound per-peer latency: a runaway buffer means clock drift.
            if (peer.jitter.size() > mono_bytes * 8) {
                peer.jitter.remove(0, peer.jitter.size() - mono_bytes * 4);
            }
        }
        if (!audible) {
            return; // every peer starved this tick; the sink rides its buffer
        }
        // Mixed mono frame -> duplicated stereo: voice in both ears.
        std::vector<int16_t> stereo(ether_call::kFrameSamples * 2);
        for (std::size_t i = 0; i < ether_call::kFrameSamples; i += 1) {
            const auto sample = static_cast<int16_t>(std::clamp(mix[i], -32768, 32767));
            stereo[i * 2] = sample;
            stereo[i * 2 + 1] = sample;
        }
        audio_play_io_->write(reinterpret_cast<const char*>(stereo.data()),
                              static_cast<qint64>(stereo.size() * 2));
    }
}

void CallManager::encode_camera_frame() {
    if (camera_off_ || screen_sharing_ || camera_frame_.isNull()) {
        return;
    }
    const QImage image = camera_frame_;
    if (camera_encoder_ == nullptr || camera_encoder_width_ != image.width() ||
        camera_encoder_height_ != image.height()) {
        camera_encoder_ =
            std::make_unique<ether_call::Vp8Encoder>(image.width(), image.height(), 500);
        camera_encoder_width_ = image.width();
        camera_encoder_height_ = image.height();
    }
    const auto i420 = ether_call::rgba_to_i420(image.constBits(), image.width(), image.height());
    const auto vp8 = camera_encoder_->encode(i420, false);
    if (vp8.empty()) {
        return;
    }
    push_video_frame(vp8);
    // Self preview every few frames keeps the paint cost trivial.
    if (view_ != nullptr && preview_counter_++ % 5 == 0) {
        view_->set_tile(QStringLiteral("self"), tr("you"), image);
    }
}

void CallManager::send_screen_frame() {
    if (!screen_sharing_) {
        return;
    }
    // The native capture caches its latest frame; the desktop fallback grabs
    // on the tick (GDI/X11 only — the reason the native path exists).
    QImage image;
    if (share_fallback_) {
        QScreen* screen = QGuiApplication::primaryScreen();
        if (screen == nullptr) {
            return;
        }
        image = screen->grabWindow(0).toImage();
    } else {
        image = screen_frame_;
    }
    if (image.isNull()) {
        return;
    }
    image = image.convertToFormat(QImage::Format_RGBA8888);
    if (image.width() > 1280) {
        image = image.scaledToWidth(1280, Qt::SmoothTransformation);
    }
    if (screen_encoder_ == nullptr || screen_encoder_width_ != image.width() ||
        screen_encoder_height_ != image.height()) {
        screen_encoder_ =
            std::make_unique<ether_call::Vp8Encoder>(image.width(), image.height(), 1200);
        screen_encoder_width_ = image.width();
        screen_encoder_height_ = image.height();
    }
    const auto i420 = ether_call::rgba_to_i420(image.constBits(), image.width(), image.height());
    const auto vp8 = screen_encoder_->encode(i420, false);
    if (vp8.empty()) {
        return;
    }
    push_video_frame(vp8);
    if (view_ != nullptr && preview_counter_++ % 5 == 0) {
        view_->set_tile(QStringLiteral("self"), tr("sharing"), image);
    }
}

// One video track per peer carries camera and screen share alike; the
// timestamp rides the wall clock so content switches stay paced.
void CallManager::push_video_frame(const std::vector<uint8_t>& vp8) {
    if (!logged_video_send_) {
        logged_video_send_ = true;
        qWarning() << "call: first video frame sent," << vp8.size() << "bytes";
    } else if (video_frames_sent_ += 1, video_frames_sent_ % 250 == 0) {
        qWarning() << "call: video frames sent so far:" << video_frames_sent_;
    }
    const auto timestamp = static_cast<std::uint32_t>(video_clock_.elapsed() * 90); // 90 kHz clock
    for (auto& [id, peer] : peers_) {
        if (peer.video_track == nullptr || peer.video_config == nullptr ||
            !peer.video_track->isOpen()) {
            continue; // still negotiating, or already gone
        }
        peer.video_config->timestamp = peer.video_config->startTimestamp + timestamp;
        try {
            peer.video_track->send(reinterpret_cast<const std::byte*>(vp8.data()), vp8.size());
        } catch (const std::exception&) {
            // Same race as audio: the flag can flip while the peer drops.
        }
    }
}

// Both arrive queued on the GUI thread from the track callbacks.
void CallManager::on_remote_audio(const std::string& peer_id, const rtc::binary& packet) {
    if (audio_codec_ == nullptr) {
        return;
    }
    if (!logged_audio_recv_) {
        logged_audio_recv_ = true;
        qWarning() << "call: first audio frame received," << packet.size() << "bytes";
    }
    const auto pcm =
        audio_codec_->decode(reinterpret_cast<const uint8_t*>(packet.data()), packet.size());
    const auto peer = peers_.find(peer_id);
    if (peer == peers_.end()) {
        return;
    }
    peer->second.jitter.append(reinterpret_cast<const char*>(pcm.data()),
                               static_cast<qint64>(pcm.size() * 2));
}

void CallManager::on_remote_video(const std::string& peer_id, const std::string& mid,
                                  const rtc::binary& frame) {
    const auto peer = peers_.find(peer_id);
    if (peer == peers_.end() || view_ == nullptr) {
        return;
    }
    auto decoder = peer->second.video_decoders.find(mid);
    if (decoder == peer->second.video_decoders.end()) {
        decoder =
            peer->second.video_decoders.emplace(mid, std::make_unique<ether_call::Vp8Decoder>())
                .first;
    }
    const QImage image =
        decoder->second->decode(reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
    if (image.isNull()) {
        return;
    }
    if (!logged_video_recv_) {
        logged_video_recv_ = true;
        qWarning() << "call: first video frame decoded," << image.width() << "x" << image.height();
    }
    const qint64 now = video_clock_.elapsed();
    if (now - peer->second.tile_shown_ms < 66) {
        return; // ~15 fps repaints; decoding stays continuous
    }
    peer->second.tile_shown_ms = now;
    const QString label =
        dialog_ != nullptr ? dialog_->member_name(cid_, peer_id) : QString::fromStdString(peer_id);
    view_->set_tile(QString::fromStdString(peer_id + ":" + mid), label, image);
}

void CallManager::release_media() {
    audio_timer_.stop();
    camera_timer_.stop();
    screen_timer_.stop();
    if (audio_source_ != nullptr) {
        audio_source_->stop();
        delete audio_source_;
        audio_source_ = nullptr;
        audio_io_ = nullptr;
    }
    if (audio_sink_ != nullptr) {
        audio_sink_->stop();
        delete audio_sink_;
        audio_sink_ = nullptr;
        audio_play_io_ = nullptr;
    }
    if (camera_ != nullptr) {
        camera_->stop();
        delete session_;
        delete camera_;
        delete video_sink_; // parented to the manager, so it dies here, per call
        session_ = nullptr;
        camera_ = nullptr;
        video_sink_ = nullptr;
    }
    if (screen_capture_ != nullptr) {
        screen_capture_->stop();
        delete screen_capture_;
        screen_capture_ = nullptr;
    }
    if (window_capture_ != nullptr) {
        window_capture_->stop();
        delete window_capture_;
        window_capture_ = nullptr;
    }
    delete share_session_;
    delete share_sink_;
    share_session_ = nullptr;
    share_sink_ = nullptr;
    screen_frame_ = QImage();
    share_frame_seen_ = false;
    share_fallback_ = false;
    audio_codec_.reset();
    camera_encoder_.reset();
    screen_encoder_.reset();
    camera_frame_ = QImage();
    preview_counter_ = 0;
    logged_audio_send_ = false;
    logged_audio_recv_ = false;
    logged_camera_frame_ = false;
    logged_video_send_ = false;
    logged_video_recv_ = false;
    video_frames_sent_ = 0;
    logged_mic_ = false;
    mic_silent_reads_ = 0;
    audio_frames_sent_ = 0;
    mic_carry_.clear();
    play_started_ = false;
    frame_peak_ = 0;
    mic_muted_ = false;
    camera_off_ = false;
    screen_sharing_ = false;
}
