#pragma once

#include <QWidget>

#include <ether/client/api.hpp>

class QTreeWidget;
class SyncWorker;

// File browser for one space: navigate folders, upload/download, mkdir, trash.
// All API work runs on the worker thread; results arrive via queued signals.
class BrowserPage : public QWidget {
    Q_OBJECT

  public:
    BrowserPage(SyncWorker* worker, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  signals:
    void listed(const QString& error, const QJsonArray& nodes);
    void action_done(const QString& error, const QString& what);

  private:
    void refresh();
    void enter_dir(const QString& node_id, const QString& name);
    void go_up();
    void upload();
    void download_selected();
    void mkdir();
    void trash_selected();

    struct DirEntry {
        QString id;
        QString name;
    };

    SyncWorker* worker_;
    QString space_id_;
    QString space_name_;
    std::vector<DirEntry> stack_;
    QTreeWidget* tree_{nullptr};
    QWidget* toolbar_{nullptr};
};

QString human_size(std::int64_t bytes);
