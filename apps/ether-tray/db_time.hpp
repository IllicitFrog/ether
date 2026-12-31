#pragma once

// Server timestamps arrive as DB text — naive fields plus a trailing numeric
// UTC offset, e.g. "2026-12-13 21:04:55.123-06". Slicing that text verbatim
// shows another zone's wall clock: parse the offset off the tail, read the
// fields as UTC, and render in the viewer's local zone.

#include <QDate>
#include <QDateTime>
#include <QString>
#include <QTimeZone>

#include <string>

namespace ether_tray {

// Invalid when the text is not a DB timestamp.
inline QDateTime parse_db_time(const QString& raw) {
    const QString text = raw.trimmed();
    // The offset is the last '+'/'-' past the date's own dashes, written as
    // ±HH, ±HHMM or ±HH:MM; its absence means UTC.
    int at = -1;
    for (int i = 10; i < text.size(); i += 1) {
        const QChar c = text.at(i);
        if (c == '+' || c == '-') {
            at = i;
        }
    }
    int offset_seconds = 0;
    QString base = text;
    if (at >= 0) {
        const QString digits = text.mid(at + 1).remove(QLatin1Char(':'));
        if (digits.size() != 2 && digits.size() != 4) {
            return {};
        }
        bool hours_ok = false;
        const int hours = digits.left(2).toInt(&hours_ok);
        bool minutes_ok = true;
        const int minutes = digits.size() == 4 ? digits.mid(2).toInt(&minutes_ok) : 0;
        if (!hours_ok || !minutes_ok || hours > 23 || minutes > 59) {
            return {};
        }
        const int sign = text.at(at) == QLatin1Char('-') ? -1 : 1;
        offset_seconds = sign * (hours * 60 + minutes) * 60;
        base = text.left(at);
    }
    QDateTime when;
    for (const QLatin1String format :
         {QLatin1String("yyyy-MM-dd HH:mm:ss.zzz"), QLatin1String("yyyy-MM-dd HH:mm:ss")}) {
        when = QDateTime::fromString(base, format);
        if (when.isValid()) {
            break;
        }
    }
    if (!when.isValid()) {
        return {};
    }
    when.setTimeZone(QTimeZone::utc());
    return when.addSecs(-offset_seconds).toLocalTime();
}

// "…21:04:55.123-06" → "21:04" today, "12-11 21:04" older. Chat bubbles and
// note cards group by the LOCAL date now, not the server's.
inline QString short_time(const std::string& created_at) {
    const QDateTime when = parse_db_time(QString::fromStdString(created_at));
    if (!when.isValid()) {
        return QString::fromStdString(created_at);
    }
    const QString time = when.toString(QStringLiteral("HH:mm"));
    if (when.date() == QDate::currentDate()) {
        return time;
    }
    return QStringLiteral("%1 %2").arg(when.date().toString(QStringLiteral("MM-dd")), time);
}

} // namespace ether_tray
