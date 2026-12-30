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
class CallManager;
class NotesDialog;
class ContactsDialog;
class QNetworkAccessManager;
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
    // Surfaces the chat unlock prompt at startup when an identity exists.
    void maybe_prompt_chat_unlock();
    void open_notes_dialog();
    void open_contacts_dialog();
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
    CallManager* call_manager_{nullptr};
    std::unique_ptr<ether::client::api_client> notes_api_;
    NotesDialog* notes_dialog_{nullptr};
    std::unique_ptr<ether::client::api_client> contacts_api_;
    ContactsDialog* contacts_dialog_{nullptr};
    bool page_loaded_{false};
    QWebSocket events_;
    QTimer events_retry_;
    QNetworkAccessManager* events_nam_{nullptr}; // async one-time ws tickets
    QString cert_pin_;                           // leaf digest for raw sockets
    void connect_events();
    // Creates the chat dialog once (hidden): calls lean on its era keys and
    // rosters even before the user opens it.
    void ensure_chat_dialog();
    // A GUI-thread client for a native dialog: same server, credentials and
    // TOFU pin as the shell.
    ether::client::api_client* make_dialog_client();
};
