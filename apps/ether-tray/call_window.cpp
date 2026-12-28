#include "call_window.hpp"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include "tray_theme.h"

CallWindow::CallWindow(QWidget* parent) : QWidget{parent, Qt::Window} {
    setStyleSheet(tray_theme::style_sheet());
    setWindowTitle(tr("Ether call"));
    resize(720, 540);

    info_ = new QLabel;
    info_->setProperty("role", "header");
    status_ = new QLabel;
    status_->setProperty("role", "muted");

    // Control row: emoji buttons per the tray idiom. A ringing-in call shows
    // accept/decline only; the media controls appear once joined.
    mic_btn_ = new QToolButton;
    mic_btn_->setText(QStringLiteral("🎤"));
    mic_btn_->setToolTip(tr("Mute"));
    mic_btn_->setCheckable(true);
    cam_btn_ = new QToolButton;
    cam_btn_->setText(QStringLiteral("📷"));
    cam_btn_->setToolTip(tr("Turn the camera off"));
    cam_btn_->setCheckable(true);
    screen_btn_ = new QToolButton;
    screen_btn_->setText(QStringLiteral("🖥"));
    screen_btn_->setToolTip(tr("Share the screen"));
    screen_btn_->setCheckable(true);
    accept_btn_ = new QToolButton;
    accept_btn_->setText(QStringLiteral("✅"));
    accept_btn_->setToolTip(tr("Join the call"));
    auto* hang_btn = new QToolButton;
    hang_btn->setText(QStringLiteral("⏹"));
    hang_btn->setToolTip(tr("Hang up"));
    accept_btn_->hide(); // incoming rings only

    const auto controls = new QHBoxLayout;
    controls->addStretch(1);
    controls->addWidget(mic_btn_);
    controls->addWidget(cam_btn_);
    controls->addWidget(screen_btn_);
    controls->addWidget(accept_btn_);
    controls->addWidget(hang_btn);
    controls->addStretch(1);

    const auto box = new QVBoxLayout{this};
    box->setContentsMargins(12, 12, 12, 12);
    box->setSpacing(8);
    box->addWidget(info_);
    box->addWidget(status_);
    grid_ = new QGridLayout;
    grid_->setContentsMargins(0, 0, 0, 0);
    grid_->setSpacing(8);
    box->addLayout(grid_, 1);
    box->addLayout(controls);

    connect(hang_btn, &QToolButton::clicked, this, &CallWindow::hangup_requested);
    connect(accept_btn_, &QToolButton::clicked, this, &CallWindow::accept_requested);
    connect(mic_btn_, &QToolButton::toggled, this, [this](bool checked) {
        mic_btn_->setText(checked ? QStringLiteral("🔇") : QStringLiteral("🎤"));
        mic_btn_->setToolTip(checked ? tr("Unmute") : tr("Mute"));
        if (mic_toggled != nullptr) {
            mic_toggled(checked);
        }
    });
    connect(cam_btn_, &QToolButton::toggled, this, [this](bool checked) {
        cam_btn_->setText(checked ? QStringLiteral("📷 ✕") : QStringLiteral("📷"));
        if (camera_toggled != nullptr) {
            camera_toggled(checked);
        }
    });
    connect(screen_btn_, &QToolButton::toggled, this, [this](bool checked) {
        screen_btn_->setText(checked ? QStringLiteral("🖥 ✕") : QStringLiteral("🖥"));
        screen_btn_->setToolTip(checked ? tr("Stop sharing") : tr("Share the screen"));
        if (screen_toggled != nullptr) {
            screen_toggled(checked);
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

void CallWindow::set_info(const QString& line) {
    info_->setText(line);
}

void CallWindow::set_status(const QString& note) {
    status_->setText(note);
}

void CallWindow::start_duration() {
    elapsed_.start();
    duration_timer_.start();
}

void CallWindow::show_incoming(bool incoming) {
    mic_btn_->setVisible(!incoming);
    cam_btn_->setVisible(!incoming);
    screen_btn_->setVisible(!incoming);
    accept_btn_->setVisible(incoming);
}

void CallWindow::set_video_enabled(bool allowed) {
    cam_btn_->setEnabled(allowed);
    screen_btn_->setEnabled(allowed);
}

void CallWindow::set_tile(const QString& id, const QString& label, const QImage& frame) {
    auto* tile = tiles_.value(id, nullptr);
    if (tile == nullptr) {
        tile = new QLabel;
        tile->setMinimumSize(320, 240);
        tile->setAlignment(Qt::AlignCenter);
        const int index = static_cast<int>(tiles_.size());
        grid_->addWidget(tile, index / 2, index % 2);
        tiles_.insert(id, tile);
    }
    if (frame.isNull()) {
        tile->setText(label);
        return;
    }
    tile->setPixmap(
        QPixmap::fromImage(frame).scaled(320, 240, Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

void CallWindow::drop_tile(const QString& id) {
    auto* tile = tiles_.take(id);
    if (tile != nullptr) {
        grid_->removeWidget(tile);
        tile->deleteLater();
    }
}

void CallWindow::drop_tiles_prefix(const QString& prefix) {
    for (auto it = tiles_.begin(); it != tiles_.end();) {
        if (it.key().startsWith(prefix)) {
            grid_->removeWidget(it.value());
            it.value()->deleteLater();
            it = tiles_.erase(it);
        } else {
            it += 1;
        }
    }
}
