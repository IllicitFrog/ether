#include "call_view.hpp"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPen>
#include <QStackedWidget>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

#include "tray_icons.h"
#include "tray_theme.h"

#include <cmath>

namespace {

// The web palette as icon strokes: soft ink for idle controls, white on
// lit (accent-filled) controls, ink on hover of idle controls.
const QColor kSoft{0x8a, 0x73, 0x65};
const QColor kActive{0xc7, 0x41, 0x26}; // accent: lit fills, the self frame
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
// disabled, per-icon mode. Lit buttons pass a white stroke and hover.
QIcon ctl_icon(tray_icons::Icon icon, const QColor& stroke, int rotate_degrees = 0,
               const QColor& hover = kInk) {
    QIcon out;
    for (const int logical : {16, 22, 32}) {
        out.addPixmap(tray_icons::pixmap(icon, stroke, logical, rotate_degrees), QIcon::Normal);
        out.addPixmap(tray_icons::pixmap(icon, hover, logical, rotate_degrees), QIcon::Active);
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

// The tile frame is painted onto the pixmap itself, so it hugs the video's
// exact bounds — a QSS border on the label frames the whole grid cell and
// leaves the video floating inside letterbox space. Rounded corners too.
QPixmap framed_video(const QImage& src, const QSize& area, const QColor& ink, int pen_w) {
    const QImage scaled = src.scaled(area - QSize{pen_w * 2, pen_w * 2}, Qt::KeepAspectRatio,
                                     Qt::SmoothTransformation);
    if (scaled.isNull()) {
        return QPixmap{};
    }
    QPixmap pm{scaled.width() + pen_w * 2, scaled.height() + pen_w * 2};
    pm.fill(Qt::transparent);
    QPainter p{&pm};
    p.setRenderHint(QPainter::Antialiasing);
    p.drawImage(QRect{pen_w, pen_w, scaled.width(), scaled.height()}, scaled);
    const QRectF body{pen_w / 2.0, pen_w / 2.0, static_cast<double>(pm.width() - pen_w),
                      static_cast<double>(pm.height() - pen_w)};
    p.setPen(QPen{ink, static_cast<double>(pen_w)});
    p.drawRoundedRect(body, 8, 8);
    return pm;
}

} // namespace

CallView::CallView(QWidget* parent) : QWidget{parent} {
    info_ = new QLabel;
    info_->setProperty("role", "header");
    status_ = new QLabel;
    status_->setProperty("role", "muted");

    // Control row: themed SVG icons per the web idiom. One rule everywhere:
    // lit (checked) = the feature is live. A ringing-in call shows
    // accept/decline only; the media controls appear once joined.
    mic_btn_ = ctl_button(tray_icons::Icon::Mic, kSoft);
    mic_btn_->setToolTip(tr("Mute"));
    mic_btn_->setCheckable(true);
    cam_btn_ = ctl_button(tray_icons::Icon::VideoOff, kSoft);
    cam_btn_->setToolTip(tr("Turn the camera on"));
    cam_btn_->setCheckable(true);
    screen_btn_ = ctl_button(tray_icons::Icon::Screen, kSoft);
    screen_btn_->setToolTip(tr("Share the screen"));
    screen_btn_->setCheckable(true);
    full_btn_ = ctl_button(tray_icons::Icon::Expand, kSoft);
    full_btn_->setToolTip(tr("Full screen"));
    accept_btn_ = ctl_button(tray_icons::Icon::Phone, kLit, "danger");
    accept_btn_->setToolTip(tr("Join the call"));
    // The phone laid face-down reads as "end call"; the slashed handset reads
    // as clutter at this size.
    auto* hang_btn = ctl_button(tray_icons::Icon::Phone, kLit, "danger", 135);
    hang_btn->setToolTip(tr("Hang up"));
    accept_btn_->hide(); // incoming rings only

    // Bottom strip: the controls centered, the local camera/share video
    // docked to their right. The received feeds own the space above.
    strip_ = new QHBoxLayout;
    strip_->addStretch(1);
    strip_->addWidget(mic_btn_);
    strip_->addWidget(cam_btn_);
    strip_->addWidget(screen_btn_);
    strip_->addWidget(full_btn_);
    // The hang-up ends the call for everyone: give it air so it never reads
    // as a fifth media toggle.
    strip_->addSpacing(14);
    strip_->addWidget(accept_btn_);
    strip_->addWidget(hang_btn);
    strip_->addStretch(1);
    strip_->setSpacing(8);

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
    box->setContentsMargins(12, 4, 12, 4);
    box->setSpacing(8);
    box->addWidget(info_);
    box->addWidget(status_);
    box->addWidget(stack_, 1);
    box->addLayout(strip_);

    connect(hang_btn, &QToolButton::clicked, this, &CallView::hangup_requested);
    connect(accept_btn_, &QToolButton::clicked, this, &CallView::accept_requested);
    connect(mic_btn_, &QToolButton::toggled, this, [this](bool on) {
        // Lit = accent fill + white glyph; idle = white circle + soft ink.
        mic_btn_->setIcon(on ? ctl_icon(tray_icons::Icon::Mic, kLit, 0, kLit)
                             : ctl_icon(tray_icons::Icon::MicOff, kSoft));
        mic_btn_->setToolTip(on ? tr("Mute") : tr("Unmute"));
        set_on(mic_btn_, on);
        if (mic_toggled != nullptr) {
            mic_toggled(on);
        }
    });
    mic_btn_->setChecked(true); // the mic starts live
    connect(cam_btn_, &QToolButton::toggled, this, [this](bool on) {
        // The glyph carries the state (video vs slashed video), the fill
        // carries "live".
        cam_btn_->setIcon(on ? ctl_icon(tray_icons::Icon::Video, kLit, 0, kLit)
                             : ctl_icon(tray_icons::Icon::VideoOff, kSoft));
        cam_btn_->setToolTip(on ? tr("Turn the camera off") : tr("Turn the camera on"));
        set_on(cam_btn_, on);
        if (camera_toggled != nullptr) {
            camera_toggled(on);
        }
    });
    connect(screen_btn_, &QToolButton::toggled, this, [this](bool on) {
        screen_btn_->setIcon(on ? ctl_icon(tray_icons::Icon::Screen, kLit, 0, kLit)
                                : ctl_icon(tray_icons::Icon::Screen, kSoft));
        screen_btn_->setToolTip(on ? tr("Stop sharing") : tr("Share the screen"));
        set_on(screen_btn_, on);
        if (screen_toggled != nullptr) {
            screen_toggled(on);
        }
    });
    // Pure view behavior: the window goes fullscreen and back on click.
    connect(full_btn_, &QToolButton::clicked, this, [this]() {
        if (window()->isFullScreen()) {
            window()->showNormal();
        } else {
            window()->showFullScreen();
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
    full_btn_->setVisible(!incoming);
    accept_btn_->setVisible(incoming);
}

void CallView::set_camera_on(bool on) {
    // Fires toggled(), which swaps the glyph and reports to the manager.
    cam_btn_->setChecked(on);
}

void CallView::set_screen_on(bool on) {
    // Fires toggled() exactly like a click on the control.
    screen_btn_->setChecked(on);
}

void CallView::set_tile(const QString& id, const QString& label, const QImage& frame) {
    if (id == QStringLiteral("self")) {
        self_image_ = frame;
        render_self();
        return;
    }
    auto* tile = tiles_.value(id, nullptr);
    if (tile == nullptr) {
        tile = new QLabel;
        // Tiles grow with the stage, not with their pixmaps: Ignored policy
        // keeps the layout from reading pixmap size hints back, which would
        // ratchet the stage (and the whole window) a border wider per frame.
        tile->setMinimumSize(200, 150);
        tile->setAlignment(Qt::AlignCenter);
        tile->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        tiles_.insert(id, tile);
        reflow_grid();
        stack_->setCurrentIndex(0); // the tiles page
    }
    if (frame.isNull()) {
        tile_images_.remove(id);
        tile->setText(label);
        tile->setPixmap(QPixmap{});
        return;
    }
    tile_images_.insert(id, frame);
    rescale_tile(id);
}

// Reflows the remote tiles into a ceil(sqrt(n)) column grid, so any count
// divides the video area evenly (1 full, 2 side by side, 4 in a square…).
void CallView::reflow_grid() {
    const int n = static_cast<int>(tiles_.size());
    if (n == 0) {
        return;
    }
    const int cols = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n))));
    const int rows = (n + cols - 1) / cols;
    int i = 0;
    for (auto it = tiles_.cbegin(); it != tiles_.cend(); ++it, i += 1) {
        grid_->addWidget(it.value(), i / cols, i % cols);
    }
    for (int c = 0; c < cols; c += 1) {
        grid_->setColumnStretch(c, 1);
    }
    for (int r = 0; r < rows; r += 1) {
        grid_->setRowStretch(r, 1);
    }
}

void CallView::render_self() {
    // The local camera/share video sits in the bottom strip, docked to the
    // right of the controls; the area above belongs to the received feeds.
    if (self_image_.isNull()) {
        if (self_pip_ != nullptr) {
            self_pip_->hide();
        }
        return;
    }
    if (self_pip_ == nullptr) {
        self_pip_ = new QLabel;
        self_pip_->setAlignment(Qt::AlignCenter);
        strip_->addWidget(self_pip_);
    }
    self_pip_->setPixmap(framed_video(self_image_, QSize{280, 96}, kActive, 2));
    self_pip_->setText({});
    self_pip_->show();
}

// The stored frame rescales into the tile's area, plain: received videos
// carry no frame — only the self tile in the strip is framed.
void CallView::rescale_tile(const QString& id) {
    auto* tile = tiles_.value(id, nullptr);
    const QImage image = tile_images_.value(id);
    if (tile == nullptr || image.isNull()) {
        return;
    }
    tile->setPixmap(QPixmap::fromImage(image).scaled(tile->size().expandedTo(tile->minimumSize()),
                                                     Qt::KeepAspectRatio,
                                                     Qt::SmoothTransformation));
}

void CallView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    for (auto it = tiles_.cbegin(); it != tiles_.cend(); ++it) {
        rescale_tile(it.key());
    }
}

void CallView::drop_tile(const QString& id) {
    if (id == QStringLiteral("self")) {
        self_image_ = QImage();
        // Hide rather than destroy: the label stays in the strip layout, so
        // re-engaging the camera or share simply shows it again.
        if (self_pip_ != nullptr) {
            self_pip_->hide();
        }
        if (tiles_.empty()) {
            stack_->setCurrentWidget(placeholder_);
        }
        return;
    }
    auto* tile = tiles_.take(id);
    tile_images_.remove(id);
    if (tile == nullptr) {
        return;
    }
    grid_->removeWidget(tile);
    tile->deleteLater();
    if (tiles_.empty()) {
        stack_->setCurrentWidget(placeholder_);
    } else {
        reflow_grid();
    }
}

void CallView::drop_tiles_prefix(const QString& prefix) {
    for (auto it = tiles_.begin(); it != tiles_.end();) {
        if (it.key().startsWith(prefix)) {
            grid_->removeWidget(it.value());
            it.value()->deleteLater();
            tile_images_.remove(it.key());
            it = tiles_.erase(it);
        } else {
            ++it;
        }
    }
    if (tiles_.empty()) {
        stack_->setCurrentWidget(placeholder_);
    } else {
        reflow_grid();
    }
}
