#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QSet>
#include <QString>

class QPushButton;
class QTreeWidget;

// Folder-sync dialog: one row per space<->folder binding with live sync
// state, plus add/remove bindings and pause control. Launched from the tray
// menu — the webview shell has no other native UI.
class SyncDialog : public QDialog {
    Q_OBJECT

  public:
    SyncDialog(const QString& host, const QString& port, const QString& token, bool tls,
               QWidget* parent = nullptr);

    void refresh_bindings(const QJsonObject& state);

  signals:
    void bind_requested(const QString& space_id, const QString& space_name, const QString& folder,
                        const QString& direction);
    void unbind_requested(const QString& space_id);
    void sync_now_requested();
    void pause_toggled(bool paused);

  private:
    void add_binding();

    QString host_;
    QString port_;
    QString token_;
    bool tls_{false};
    QTreeWidget* tree_{nullptr};
    QPushButton* pause_button_{nullptr};
    // Spaces already bound: the add picker skips them. Their folders too —
    // one directory must not sync into two spaces.
    QSet<QString> bound_ids_;
    QSet<QString> bound_folders_;
};
