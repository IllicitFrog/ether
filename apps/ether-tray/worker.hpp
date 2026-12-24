#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <map>
#include <memory>
#include <set>

#include <ether/client/api.hpp>
#include <ether/client/sync.hpp>

// Owns the api client and one sync engine per (space, folder) pair. Lives on
// its own thread so blocking sync passes never stall the tray UI.
class SyncWorker : public QObject {
    Q_OBJECT

  public:
    struct FolderBinding {
        QString space_id;
        QString space_name;
        QString folder;
        // "both" | "push" | "pull" — read-only sources sync with push, the
        // same shape ctl.toml pairs carry.
        QString direction{"both"};
        bool busy{false};
        QString last_error;
        QString last_pass;
        ether::client::sync_engine::stats last_stats{};
        // Per-binding error back-off: a flaky server for one space must not
        // hammer (or stall) the others' cadence.
        int consecutive_errors{0};
        std::chrono::steady_clock::time_point next_attempt{};
    };

    explicit SyncWorker(QString host, QString port, QString token, bool tls,
                        QString pin = QString(), QObject* parent = nullptr);

  public slots:
    // Timer wiring; must run on the worker thread (QThread::started).
    void init();
    void set_paused(bool paused);
    void bind_folder(const QString& space_id, const QString& space_name, const QString& folder,
                     const QString& direction);
    void unbind_folder(const QString& space_id);
    void sync_all();
    void watch_event();
    // Polls GET /notifications for the tray toast. Runs on its own timer,
    // independent of the sync pause.
    void poll_notifications();
    // Compares this build against the server's version; a mismatch raises a
    // one-time out-of-date toast (see the update_available signal).
    void check_version();

  signals:
    // The set of bindings changed (bind/unbind/config load) or a bound space
    // was renamed — watchers and persisted state must be rebuilt.
    void bindings_changed(const QJsonObject& bindings);
    // A pass updated status text or counters; cheap to consume, fires often.
    void state_changed(const QJsonObject& bindings);
    void status(const QString& line);
    void auth_failed();
    // A notification the tray has not shown yet (title, body, in-app link).
    void notify_arrived(const QString& title, const QString& body, const QString& link);
    // Outstanding unread chat messages (drives the tray icon badge dot).
    void unread_chats(int count);
    // This build is OLDER than the connected server's (server version
    // string). Fired at most once per distinct server version per tray run.
    void update_available(const QString& server_version);

  private:
    // Applies the server's current space names to bound folders, at most once
    // per interval; emits bindings_changed when a name changed.
    void refresh_names();
    void run_binding(FolderBinding& binding);
    QJsonObject bindings_description() const;

    QString host_;
    QString port_;
    QString token_;
    bool paused_{false};
    std::unique_ptr<ether::client::api_client> api_;
    std::map<QString, std::unique_ptr<ether::client::sync_engine>> engines_;
    std::map<QString, FolderBinding> bindings_;
    QTimer ticker_;
    QTimer debounce_;
    QTimer notify_timer_;
    QTimer version_timer_;
    std::chrono::steady_clock::time_point names_checked_{};
    // Notification ids already seen (or toasted); seeded on the first poll so
    // a tray start does not toast the whole history.
    std::map<QString, bool> seen_notes_;
    // Server versions already warned about this run (out-of-date toasts).
    std::set<QString> warned_versions_;
};
