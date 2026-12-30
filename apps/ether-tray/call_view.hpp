#pragma once

// The in-call stage: video tiles as labels refreshed from decoded frames,
// the roster line, and mic/camera/screen/hang-up controls (accept/decline
// while a call rings in). It is embedded in the chat dialog's right pane by
// the manager; tiles arrive per peer id ("self" is the local camera or
// shared screen preview).

#include <QElapsedTimer>
#include <QImage>
#include <QMap>
#include <QString>
#include <QTimer>
#include <QWidget>

#include <functional>

class QGridLayout;
class QLabel;
class QStackedWidget;
class QToolButton;

class CallView : public QWidget {
    Q_OBJECT

  public:
    explicit CallView(QWidget* parent = nullptr);

    void set_info(const QString& line); // who and what (name · voice/video)
    void set_status(const QString& note);
    // Centered text shown while no tiles exist (voice calls, pre-connect).
    void set_placeholder(const QString& note);
    void set_tile(const QString& id, const QString& label, const QImage& frame);
    void drop_tile(const QString& id);
    // A peer can own several tiles (camera mid plus a renegotiated screen
    // share mid): one call drops them all.
    void drop_tiles_prefix(const QString& prefix);
    void start_duration();
    // Incoming rings show accept/decline; joining swaps in the call controls.
    void show_incoming(bool incoming);
    // Audio calls carry no camera control at all; screen share stays
    // available everywhere (voice calls renegotiate a video m-line on use).
    void set_camera_available(bool available);
    // Reflects the manager's camera state (a screen-first call starts off).
    void set_camera_on(bool on);
    // Toggle hooks the manager wires; toggled(true) means muted/off/sharing.
    std::function<void(bool)> mic_toggled;
    std::function<void(bool)> camera_toggled;
    std::function<void(bool)> screen_toggled;

  signals:
    void accept_requested();
    void hangup_requested();

  private:
    QMap<QString, QLabel*> tiles_;
    QGridLayout* grid_{nullptr};
    QStackedWidget* stack_{nullptr};
    QLabel* placeholder_{nullptr};
    QLabel* info_{nullptr};
    QLabel* status_{nullptr};
    QToolButton* mic_btn_{nullptr};
    QToolButton* cam_btn_{nullptr};
    QToolButton* screen_btn_{nullptr};
    QToolButton* accept_btn_{nullptr};
    QTimer duration_timer_;
    QElapsedTimer elapsed_;
};
