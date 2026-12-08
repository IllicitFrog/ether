#pragma once

#include <QDialog>
#include <QLabel>
#include <QPointer>
#include <QWidget>

#include <ether/client/api.hpp>

#include <vector>

class QComboBox;
class QListWidget;
class QListWidgetItem;
class QScrollArea;
class SyncWorker;

// Native gallery for pictures spaces: folder navigation over the node tree,
// thumbnail grid, click-to-enlarge lightbox with EXIF details. Mirrors the web
// photos view.
class PhotosPage : public QWidget {
    Q_OBJECT

  public:
    explicit PhotosPage(SyncWorker* worker, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  private:
    void load_folder();
    void open_lightbox(int index);
    void upload_files();
    void new_folder();

    SyncWorker* worker_;
    QString space_id_;
    QString space_name_;
    int current_lightbox_{-1}; // photos_ index shown in the open lightbox
    // Folder chain from the space root to the current folder.
    struct folder_step {
        QString id; // empty = root
        QString name;
    };
    std::vector<folder_step> path_;
    std::vector<ether::client::remote_node> photos_; // lightbox order = grid order
    QLabel* title_{nullptr};
    QLabel* breadcrumb_{nullptr};
    QListWidget* grid_{nullptr};
};
