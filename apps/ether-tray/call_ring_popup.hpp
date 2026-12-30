#pragma once

// The incoming-call toast: a small frameless card in the screen's bottom
// corner (where the web drops its toasts) with accept/decline. It never
// steals focus and dies with the ring — the call stage lives in the chat
// dialog, not here.

#include <QString>
#include <QWidget>

class QLabel;

class CallRingPopup : public QWidget {
    Q_OBJECT

  public:
    explicit CallRingPopup(QWidget* parent = nullptr);

    void set_call(const QString& name, const QString& kind);

  signals:
    void accept_requested();
    void decline_requested();

  private:
    QLabel* name_{nullptr};
    QLabel* kind_{nullptr};
};
