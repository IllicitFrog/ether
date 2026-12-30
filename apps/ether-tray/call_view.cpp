#include "call_view.hpp"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QStackedWidget>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

#include "tray_icons.h"
#include "tray_theme.h"

namespace {

// The web palette as icon strokes: soft ink for idle controls, primary-dark
// on a toggled-off control, white on the filled accept/hang-up buttons.
const QColor kSoft{0x8a, 0x73, 0x65};
const QColor kActive{0xc7, 0x41, 0x26};
const QColor kLit{0xff, 0xff, 0xff};
const QColor kInk{0x2d, 0x1c, 0x15};
const QColor kFaded{138, 115, 101, 80}; // disabled media controls

// QSS property selectors ([on="true"]) only re-evaluate after a re-polish.
void set_on(QToolButton* button, bool on) {
    button->setProperty("on", on ? QStringLiteral("true") : QString());
    button->style()->unpolish(button);
    button->style()->polish(button);
}

// A control's icon set: the stroke for idle and hover, a faded stroke while
// disabled, per-icon mode.
QIcon ctl_icon(tray_icons::Icon icon, const QColor& stroke, int rotate_degrees = 0) {
    QIcon out;
    for (const int logical : {16, 22, 32}) {
        out.addPixmap(tray_icons::pixmap(icon, stroke, logical, rotate_degrees), QIcon::Normal);
        out.addPixmap(tray_icons::pixmap(icon, kInk, logical, rotate_degrees), QIcon::Active);
        out.addPixmap(tray_icons::pixmap(icon, kFaded, logical, rotate_degrees), QIcon::Disabled);
    }
    return out;
}

QToolButton* ctl_button(tray_icons::Icon icon, const QColor& color, const char* kind = nullptr,
                        int rotate_degrees = 0) {
    auto* button = new QToolButton;
    button->setIcon(ctl_icon(icon, color, rotate_degrees));
    button->setIconSize(QSize{18, 18});
    button->setFixedSize(38, 38);
    button->setProperty("role", "callCtl");
    if (kind != nullptr) {
        button->setProperty("kind", kind);
    }
    return button;
}

} // namespace

CallView::CallView(QWidget* parent) : QWidget{parent} {
    info_ = new QLabel;
    info_->setProperty("role", "header");
    status_ = new QLabel;
    status_->setProperty("role", "muted");

    // Control row: themed SVG icons per the web idiom. A ringing-in call
    // shows accept/decline only; the media controls appear once joined.
    mic_btn_ = ctl_button(tray_icons::Icon::Mic, kSoft);
    mic_btn_->setToolTip(tr("Mute"));
    mic_btn_->setCheckable(true);
    cam_btn_ = ctl_button(tray_icons::Icon::Video, kSoft);
    cam_btn_->setToolTip(tr("Turn the camera off"));
    cam_btn_->setCheckable(true);
    screen_btn_ = ctl_button(tray_icons::Icon::Screen, kSoft);
    screen_btn_->setToolTip(tr("Share the screen"));
    screen_btn_->setCheckable(true);
    accept_btn_ = ctl_button(tray_icons::Icon::Phone, kLit, "danger");
    accept_btn_->setToolTip(tr("Join the call"));
    // The phone laid face-down reads as "end call"; the slashed handset reads
    // as clutter at this size.
    auto* hang_btn = ctl_button(tray_icons::Icon::Phone, kLit, "danger", 135);
    hang_btn->setToolTip(tr("Hang up"));
    accept_btn_->hide(); // incoming rings only

    const auto controls = new QHBoxLayout;
    controls->addStretch(1);
    controls->addWidget(mic_btn_);
    controls->addWidget(cam_btn_);
    controls->addWidget(screen_btn_);
    // The hang-up ends the call for everyone: give it air so it never reads
    // as a fourth media toggle.
    controls->addSpacing(14);
    controls->addWidget(accept_btn_);
    controls->addWidget(hang_btn);
    controls->addStretch(1);
    controls->setSpacing(8);

    // Voice-only calls never produce tiles: a centered placeholder keeps the
    // stage from reading as a blank pane until the first frame lands.
    stack_ = new QStackedWidget;
    auto* tiles_page = new QWidget;
    grid_ = new QGridLayout{tiles_page};
    grid_->setContentsMargins(0, 0, 0, 0);
    grid_->setSpacing(8);
    placeholder_ = new QLabel;
    placeholder_->setAlignment(Qt::AlignCenter);
    placeholder_->setProperty("role", "muted");
    placeholder_->setWordWrap(true);
    stack_->addWidget(tiles_page);
    stack_->addWidget(placeholder_);
    stack_->setCurrentWidget(placeholder_);

    const auto box = new QVBoxLayout{this};
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(8);
    box->addWidget(info_);
    box->addWidget(status_);
    box->addWidget(stack_, 1);
    box->addLayout(controls);

    connect(hang_btn, &QToolButton::clicked, this, &CallView::hangup_requested);
    connect(accept_btn_, &QToolButton::clicked, this, &CallView::accept_requested);
    connect(mic_btn_, &QToolButton::toggled, this, [this](bool on) {
        mic_btn_->setIcon(
            ctl_icon(on ? tray_icons::Icon::MicOff : tray_icons::Icon::Mic, on ? kActive : kSoft));
        mic_btn_->setToolTip(on ? tr("Unmute") : tr("Mute"));
        set_on(mic_btn_, on);
        if (mic_toggled != nullptr) {
            mic_toggled(on);
        }
    });
    connect(cam_btn_, &QToolButton::toggled, this, [this](bool on) {
        cam_btn_->setIcon(ctl_icon(tray_icons::Icon::Video, on ? kActive : kSoft));
        cam_btn_->setToolTip(on ? tr("Turn the camera on") : tr("Turn the camera off"));
        set_on(cam_btn_, on);
        if (camera_toggled != nullptr) {
            camera_toggled(on);
        }
    });
    connect(screen_btn_, &QToolButton::toggled, this, [this](bool on) {
        screen_btn_->setIcon(ctl_icon(tray_icons::Icon::Screen, on ? kActive : kSoft));
        screen_btn_->setToolTip(on ? tr("Stop sharing") : tr("Share the screen"));
        set_on(screen_btn_, on);
        if (screen_toggled != nullptr) {
            screen_toggled(on);
        }
    });

    duration_timer_.setInterval(1000);
    connect(&duration_timer_, &QTimer::timeout, this, [this] {
        const qint64 seconds = elapsed_.elapsed() / 1000;
        status_->setText(tr("Connected · %1:%2")
                             .arg(seconds / 60, 2, 10, QLatin1Char('0'))
                             .arg(seconds % 60, 2, 10, QLatin1Char('0')));
    });
}

void CallView::set_info(const QString& line) {
    info_->setText(line);
}

void CallView::set_status(const QString& note) {
    status_->setText(note);
}

void CallView::set_placeholder(const QString& note) {
    placeholder_->setText(note);
}

void CallView::start_duration() {
    elapsed_.start();
    duration_timer_.start();
}

void CallView::show_incoming(bool incoming) {
    mic_btn_->setVisible(!incoming);
    cam_btn_->setVisible(!incoming);
    screen_btn_->setVisible(!incoming);
    accept_btn_->setVisible(incoming);
}

void CallView::set_camera_available(bool available) {
    // Audio calls carry no camera m-line: drop the control entirely rather
    // than disable it. Screen share renegotiates on demand, so it stays.
    cam_btn_->setVisible(available);
}

void CallView::set_camera_on(bool on) {
    // Fires toggled(), which swaps the glyph and reports to the manager.
    cam_btn_->setChecked(on);
}

void CallView::set_tile(const QString& id, const QString& label, const QImage& frame) {
    auto* tile = tiles_.value(id, nullptr);
    if (tile == nullptr) {
        tile = new QLabel;
        tile->setMinimumSize(280, 210);
        tile->setAlignment(Qt::AlignCenter);
        const int index = static_cast<int>(tiles_.size());
        grid_->addWidget(tile, index / 2, index % 2);
        tiles_.insert(id, tile);
        stack_->setCurrentIndex(0); // the tiles page
    }
    if (frame.isNull()) {
        tile->setText(label);
        return;
    }
    tile->setPixmap(
        QPixmap::fromImage(frame).scaled(280, 210, Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

void CallView::drop_tile(const QString& id) {
    auto* tile = tiles_.take(id);
    if (tile == nullptr) {
        return;
    }
    grid_->removeWidget(tile);
    tile->deleteLater();
    if (tiles_.empty()) {
        stack_->setCurrentWidget(placeholder_);
    }
}

void CallView::drop_tiles_prefix(const QString& prefix) {
    for (auto it = tiles_.begin(); it != tiles_.end();) {
        if (it.key().startsWith(prefix)) {
            grid_->removeWidget(it.value());
            it.value()->deleteLater();
            it = tiles_.erase(it);
        } else {
            ++it;
        }
    }
    if (tiles_.empty()) {
        stack_->setCurrentWidget(placeholder_);
    }
}
