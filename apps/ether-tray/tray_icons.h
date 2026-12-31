#pragma once

// The web app's Lucide-style icons as Qt icons. The path data mirrors
// apps/web/src/icons.ts so the tray buttons read like the same product;
// currentColor is substituted with the requested theme color because
// QSvgRenderer has no CSS cascade. Rendered at 2x device pixels for HiDPI.

#include <QColor>
#include <QIcon>
#include <QPainter>
#include <QPixmap>
#include <QString>
#include <QSvgRenderer>

namespace tray_icons {

enum class Icon {
    Send,
    Close,
    Paperclip,
    Video,
    VideoOff,
    Phone,
    PhoneOff,
    Mic,
    MicOff,
    Screen,
    Expand
};

// Path bodies only; the stroke wrapper is shared and filled below.
inline QString icon_paths(Icon icon) {
    switch (icon) {
    case Icon::Send:
        return QStringLiteral(R"(<path d="m22 2-7 20-4-9-9-4Z"/><path d="M22 2 11 13"/>)");
    case Icon::Close:
        return QStringLiteral(R"(<path d="M18 6 6 18"/><path d="m6 6 12 12"/>)");
    case Icon::Paperclip:
        return QStringLiteral(
            R"(<path d="m21.44 11.05-9.19 9.19a6 6 0 0 1-8.49-8.49l8.57-8.57A4 4 0 1 1 18 8.84l)"
            R"(-8.59 8.57a2 2 0 0 1-2.83-2.83l8.49-8.48"/>)");
    case Icon::Video:
        return QStringLiteral(
            R"(<rect x="3" y="6" width="13" height="12" rx="2"/><path d="m16 10 5-3v10l-5-3"/>)");
    case Icon::VideoOff:
        return QStringLiteral(R"(<path d="m10.5 6 5.5 0a2 2 0 0 1 2 2v8a2 2 0 0 1-.7 1.5"/>)"
                              R"(<path d="m16 13 5-3v8l-3.5-2.1"/>)"
                              R"(<path d="m3 5 18 16"/>)"
                              R"(<path d="M3 13v-5a2 2 0 0 1 2-2h.5"/>)");
    case Icon::Phone:
        return QStringLiteral(
            R"(<path d="M22 16.92v3a2 2 0 0 1-2.18 2 19.79 19.79 0 0 1-8.63-3.07 19.5 19.5 0 0 1)"
            R"(-6-6 19.79 19.79 0 0 1-3.07-8.67A2 2 0 0 1 4.11 2h3a2 2 0 0 1 2 1.72 12.84 12.84 0 0 0 .7 2.81)"
            R"( 2 2 0 0 1-.45 2.11L8.09 9.91a16 16 0 0 0 6 6l1.27-1.27a2 2 0 0 1 2.11-.45)"
            R"( 12.84 12.84 0 0 0 2.81.7A2 2 0 0 1 22 16.92z"/>)");
    case Icon::PhoneOff:
        return QStringLiteral(
            R"(<path d="M10.68 13.31a16 16 0 0 0 3.41 2.6l1.27-1.27a2 2 0 0 1 2.11-.45)"
            R"( 12.84 12.84 0 0 0 2.81.7A2 2 0 0 1 22 16.92v3a2 2 0 0 1-2.18 2)"
            R"( 19.79 19.79 0 0 1-8.63-3.07 19.42 19.42 0 0 1-3.33-2.67m-2.67-2.67)"
            R"(a19.79 19.79 0 0 1-3.07-8.63A2 2 0 0 1 4.11 2h3a2 2 0 0 1 2 1.72 12.84 12.84 0 0 0 .7 2.81)"
            R"( 2 2 0 0 1-.45 2.11L8.09 9.91"/><path d="m2 2 20 20"/>)");
    case Icon::Mic:
        return QStringLiteral(R"(<path d="M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z"/>)"
                              R"(<path d="M19 10v2a7 7 0 0 1-14 0v-2"/><path d="M12 19v3"/>)");
    case Icon::MicOff:
        return QStringLiteral(
            R"(<path d="m2 2 20 20"/><path d="M9 5a3 3 0 0 1 6 0v7a3 3 0 0 1-.6 1.8"/>)"
            R"(<path d="M5 10v2a7 7 0 0 0 12 5"/><path d="M12 19v3"/>)");
    case Icon::Screen:
        return QStringLiteral(
            R"(<rect x="2" y="3" width="20" height="14" rx="2"/><path d="M8 21h8"/>)"
            R"(<path d="m9 10 3-3 3 3"/><path d="M12 7v6"/>)");
    case Icon::Expand:
        return QStringLiteral(R"(<path d="M15 3h6v6"/><path d="M9 21H3v-6"/>)"
                              R"(<path d="M21 3l-7 7"/><path d="M3 21l7-7"/>)");
    }
    return {};
}

inline QPixmap pixmap(Icon icon, const QColor& color, int logical = 18, int rotate_degrees = 0) {
    QString body = icon_paths(icon);
    if (rotate_degrees != 0) {
        // Rotating the phone glyph (135°) gives the classic end-call receiver.
        body = QStringLiteral(R"svg(<g transform="rotate(%1 12 12)">%2</g>)svg")
                   .arg(rotate_degrees)
                   .arg(body);
    }
    const QString svg =
        QStringLiteral(R"(<svg viewBox="0 0 24 24" fill="none" stroke="%1" stroke-width="2")"
                       R"( stroke-linecap="round" stroke-linejoin="round">%2</svg>)")
            .arg(color.name(), body);
    QSvgRenderer renderer{svg.toUtf8()};
    QPixmap pm{logical * 2, logical * 2};
    pm.fill(Qt::transparent);
    QPainter painter{&pm};
    renderer.render(&painter, QRectF{pm.rect()});
    pm.setDevicePixelRatio(2.0);
    return pm;
}

inline QIcon make(Icon icon, const QColor& color, int rotate_degrees = 0) {
    QIcon out;
    for (const int logical : {16, 22, 32, 44}) {
        out.addPixmap(pixmap(icon, color, logical, rotate_degrees));
    }
    return out;
}

} // namespace tray_icons
