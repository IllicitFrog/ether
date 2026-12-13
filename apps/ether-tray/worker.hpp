#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <map>
#include <memory>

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
        bool busy{false};
        QString last_error;
        QString last_pass;
        ether::client::sync_engine::stats last_stats{};
    };

    explicit SyncWorker(QString host, QString port, QString token, bool tls,
                        QString pin = QString(), QObject* parent = nullptr);

  public slots:
    // Timer wiring; must run on the worker thread (QThread::started).
    void init();
    void set_paused(bool paused);
    void bind_folder(const QString& space_id, const QString& space_name, const QString& folder);
    void unbind_folder(const QString& space_id);
    void sync_all();
    void watch_event();
    void refresh_spaces();

  signals:
    // The set of bindings changed (bind/unbind/config load) — watchers and
    // persisted state must be rebuilt.
    void bindings_changed(const QJsonObject& bindings);
    // A pass updated status text or counters; cheap to consume, fires often.
    void state_changed(const QJsonObject& bindings);
    void status(const QString& line);
    void auth_failed();
    // Space list fetched off the GUI thread: [{id, name}] pairs.
    void spaces_ready(const QJsonArray& spaces);

  private:
    void run_binding(FolderBinding& binding);
    QJsonObject bindings_description() const;

    QString host_;
    QString port_;
    QString token_;
    bool paused_{false};
    int consecutive_errors_{0};
    std::unique_ptr<ether::client::api_client> api_;
    std::map<QString, std::unique_ptr<ether::client::sync_engine>> engines_;
    std::map<QString, FolderBinding> bindings_;
    QTimer ticker_;
    QTimer debounce_;
};
