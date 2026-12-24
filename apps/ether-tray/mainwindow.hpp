#pragma once

#include <QMainWindow>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QtWebSockets/QWebSocket>

#include <memory>

class SyncDialog;
class SyncWorker;
class VaultDialog;
class ChatDialog;
class QWebEngineView;
namespace ether::client {
class api_client;
}

// The client shell: the served web UI inside a web engine view plus the
// native folder-sync dialog. Tray behavior and worker wiring live in main.
class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    MainWindow(const QUrl& server, const QString& username, const QString& token,
               SyncWorker* worker, QWidget* parent = nullptr);

    void open_sync_dialog();
    void open_vault_dialog();
    void open_chat_dialog();
    // Brings the window up and points the webview at an in-app route
    // ("#/messages", "#/vault", a notification link…).
    void navigate_to(const QString& hash);

  signals:
    void bind_requested(const QString& space_id, const QString& space_name, const QString& folder,
                        const QString& direction);
    void unbind_requested(const QString& space_id);
    void sync_now_requested();
    // A notification landed server-side: the worker should poll for toasts
    // now instead of waiting for its 30s timer.
    void notifications_pending();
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
    std::unique_ptr<ether::client::api_client> vault_api_;
    VaultDialog* vault_dialog_{nullptr};
    std::unique_ptr<ether::client::api_client> chat_api_;
    std::unique_ptr<ether::client::api_client> chat_bg_api_;
    ChatDialog* chat_dialog_{nullptr};
    bool page_loaded_{false};
    QWebSocket events_;
    QTimer events_retry_;
    void connect_events();
};
