#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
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
                        QObject* parent = nullptr);

    // Shared api client. Call only from this object's thread (the worker
    // thread): functors invoked via QMetaObject::invokeMethod(this) qualify.
    [[nodiscard]] ether::client::api_client& api() noexcept { return *api_; }

  public slots:
    void set_paused(bool paused);
    void bind_folder(const QString& space_id, const QString& space_name, const QString& folder);
    void unbind_folder(const QString& space_id);
    void sync_all();
    void watch_event();

  signals:
    // Emitted whenever any binding changes or finishes a pass.
    void bindings_changed(const QJsonObject& bindings);
    void status(const QString& line);
    void auth_failed();

  private:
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
};
