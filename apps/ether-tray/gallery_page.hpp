#pragma once

#include <QJsonArray>
#include <QLabel>
#include <QWidget>

#include <string>
#include <vector>

class SyncWorker;

class QScrollArea;
class QGridLayout;

// Gallery page for pictures spaces: thumbnail grid fetched through the sync
// worker thread, click for a metadata popup.
class GalleryPage : public QWidget {
    Q_OBJECT

  public:
    GalleryPage(SyncWorker* worker, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  private:
    void load_photos();
    void fetch_thumb(const std::string& node_id, QLabel* cell);

    SyncWorker* worker_;
    QString space_id_;
    QString space_name_;
    QScrollArea* scroll_{nullptr};
    QWidget* grid_box_{nullptr};
    QGridLayout* grid_{nullptr};
};
