#pragma once

// The in-call window: video tiles as labels refreshed from decoded frames,
// the roster line, and mic/camera/screen/hang-up controls (accept/decline
// while a call rings in). The manager wires std::function hooks for the
// controls; tiles arrive per peer id ("self" is the local camera or shared
// screen preview).

#include <QElapsedTimer>
#include <QLabel>
#include <QMap>
#include <QString>
#include <QTimer>
#include <QWidget>

class QGridLayout;
class QToolButton;

class CallWindow : public QWidget {
    Q_OBJECT

  public:
    explicit CallWindow(QWidget* parent = nullptr);

    void set_info(const QString& line); // who and what (name · voice/video)
    void set_status(const QString& note);
    void set_tile(const QString& id, const QString& label, const QImage& frame);
    void drop_tile(const QString& id);
    // A peer can own several tiles (camera mid plus a renegotiated screen
    // share mid): one call drops them all.
    void drop_tiles_prefix(const QString& prefix);
    void start_duration();
    // Incoming rings show accept/decline; joining swaps in the call controls.
    void show_incoming(bool incoming);
    // Camera and screen share only exist in calls that started as video.
    void set_video_enabled(bool allowed);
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
    QLabel* info_{nullptr};
    QLabel* status_{nullptr};
    QToolButton* mic_btn_{nullptr};
    QToolButton* cam_btn_{nullptr};
    QToolButton* screen_btn_{nullptr};
    QToolButton* accept_btn_{nullptr};
    QTimer duration_timer_;
    QElapsedTimer elapsed_;
};
