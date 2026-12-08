#pragma once

#include <QJsonObject>
#include <QWidget>

class QLabel;
class QPushButton;
class QTreeWidget;

// Folder-sync page: one row per space<->folder binding with live sync state,
// plus add/remove bindings and pause control.
class SyncPage : public QWidget {
    Q_OBJECT

  public:
    SyncPage(QString host, QString port, QString token, bool tls, QWidget* parent = nullptr);

    void refresh_bindings(const QJsonObject& state);

  signals:
    void bind_requested(const QString& space_id, const QString& space_name, const QString& folder);
    void unbind_requested(const QString& space_id);
    void sync_now_requested();
    void pause_toggled(bool paused);

  private:
    void add_binding();

    QString host_;
    QString port_;
    QString token_;
    bool tls_{false};
    QLabel* header_{nullptr};
    QTreeWidget* tree_{nullptr};
    QPushButton* pause_button_{nullptr};
};
