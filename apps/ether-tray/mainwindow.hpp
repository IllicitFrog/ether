#pragma once

#include <QMainWindow>
#include <QString>
#include <QUrl>

class SyncDialog;
class SyncWorker;
class QWebEngineView;

// The client shell: the served web UI inside a web engine view plus the
// native folder-sync dialog. Tray behavior and worker wiring live in main.
class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    MainWindow(const QUrl& server, const QString& username, const QString& token,
               SyncWorker* worker, QWidget* parent = nullptr);

    void open_sync_dialog();

  signals:
    void bind_requested(const QString& space_id, const QString& space_name, const QString& folder);
    void unbind_requested(const QString& space_id);
    void sync_now_requested();
    void pause_toggled(bool paused);
    // The tray menu renames Show/Hide as the window comes and goes.
    void visibility_changed(bool visible);

  protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

  private:
    QUrl server_;
    QString username_;
    QString token_;
    SyncWorker* worker_;
    QWebEngineView* view_{nullptr};
    SyncDialog* sync_dialog_{nullptr};
};
