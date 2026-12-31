#include "call_ring_popup.hpp"

#include <QColor>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QRect>
#include <QScreen>
#include <QSize>
#include <QToolButton>
#include <QVBoxLayout>

#include "tray_icons.h"
#include "tray_theme.h"

namespace {

// Round 38px controls matching the call stage's; accept rides the filled
// danger look (the theme's primary), decline keeps the outline + red glyph.
QToolButton* ring_button(tray_icons::Icon icon, const QColor& color, const char* kind,
                         int rotate_degrees = 0) {
    auto* button = new QToolButton;
    button->setIcon(tray_icons::make(icon, color, rotate_degrees));
    button->setIconSize(QSize{18, 18});
    button->setFixedSize(38, 38);
    button->setProperty("role", "callCtl");
    if (kind != nullptr) {
        button->setProperty("kind", kind);
    }
    return button;
}

} // namespace

CallRingPopup::CallRingPopup(QWidget* parent)
    : QWidget{parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint} {
    // Matchable by window rules: without a title, compositors see an empty
    // xdg_toplevel.title and the popup can't be pinned/positioned by name.
    setWindowTitle(tr("Ether call"));
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TranslucentBackground);

    auto* card = new QFrame;
    card->setObjectName(QStringLiteral("ringCard"));
    card->setStyleSheet(tray_theme::style_sheet());

    auto* badge = new QLabel;
    badge->setProperty("role", "badge");
    badge->setPixmap(
        tray_icons::make(tray_icons::Icon::Phone, QColor{0xe3, 0x53, 0x36}).pixmap(QSize{22, 22}));
    badge->setFixedSize(42, 42);
    badge->setAlignment(Qt::AlignCenter);

    const auto lines = new QVBoxLayout;
    lines->setSpacing(1);
    auto* title = new QLabel{tr("Incoming call")};
    title->setProperty("role", "header");
    name_ = new QLabel;
    name_->setTextFormat(Qt::PlainText); // conversation names are peer text
    name_->setProperty("role", "rowName");
    kind_ = new QLabel;
    kind_->setTextFormat(Qt::PlainText);
    kind_->setProperty("role", "muted");
    lines->addWidget(title);
    lines->addWidget(name_);
    lines->addWidget(kind_);

    auto* accept = ring_button(tray_icons::Icon::Phone, QColor{0xff, 0xff, 0xff}, "danger");
    accept->setToolTip(tr("Join the call"));
    // The face-down receiver again: same end-call glyph as the stage's.
    auto* decline = ring_button(tray_icons::Icon::Phone, QColor{0xd9, 0x2b, 0x2b}, nullptr, 135);
    decline->setToolTip(tr("Decline"));

    const auto row = new QHBoxLayout{card};
    row->setContentsMargins(14, 12, 12, 12);
    row->setSpacing(10);
    row->addWidget(badge);
    row->addLayout(lines, 1);
    row->addWidget(accept);
    row->addWidget(decline);

    // Margins leave room for the shadow, which is clipped at widget bounds.
    const auto root = new QHBoxLayout{this};
    root->setContentsMargins(14, 14, 14, 14);
    root->addWidget(card);
    auto* shadow = new QGraphicsDropShadowEffect{this};
    shadow->setBlurRadius(22);
    shadow->setOffset(0, 4);
    shadow->setColor(QColor{45, 28, 21, 55});
    setGraphicsEffect(shadow);

    connect(accept, &QToolButton::clicked, this, &CallRingPopup::accept_requested);
    connect(decline, &QToolButton::clicked, this, &CallRingPopup::decline_requested);
}

void CallRingPopup::set_call(const QString& name, const QString& kind) {
    name_->setText(name);
    kind_->setText(kind);
    adjustSize();
    // Bottom-right with the web toast margins, on the primary screen.
    if (QScreen* screen = QGuiApplication::primaryScreen(); screen != nullptr) {
        const QRect area = screen->availableGeometry();
        move(area.right() - width() + 14 - 20, area.bottom() - height() + 14 - 20);
    }
}
