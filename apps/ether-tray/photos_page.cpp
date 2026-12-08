#include "photos_page.hpp"

#include "worker.hpp"

#include <QDialog>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QTextEdit>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>
#include <functional>

namespace {

bool has_image_extension(const QString& name) {
    static const QStringList kExtensions{".jpg", ".jpeg", ".png", ".gif", ".bmp", ".webp"};
    const QString lower = name.toLower();
    return std::any_of(kExtensions.begin(), kExtensions.end(),
                       [&lower](const QString& ext) { return lower.endsWith(ext); });
}

// Fetches a thumbnail on the worker thread and hands the pixmap back to this
// page on the GUI thread. Stale fetches (page rebuilt mid-flight) are dropped
// by the receiver, not the fetcher.
void fetch_thumb(SyncWorker* worker, QWidget* page, const std::string& node_id, int size,
                 const std::function<void(QPixmap)>& deliver) {
    QMetaObject::invokeMethod(worker, [worker, page, node_id, size, deliver]() {
        std::vector<std::byte> bytes;
        try {
            bytes = worker->api().thumbnail(node_id, size);
        } catch (const std::exception&) {
            return;
        }
        QPixmap pixmap;
        pixmap.loadFromData(reinterpret_cast<const uchar*>(bytes.data()),
                            static_cast<uint>(bytes.size()), "JPEG");
        QMetaObject::invokeMethod(page, [deliver, pixmap]() { deliver(pixmap); });
    });
}

} // namespace

PhotosPage::PhotosPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    auto* outer = new QVBoxLayout{this};
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(10);

    auto* head = new QWidget{this};
    auto* head_lay = new QHBoxLayout{head};
    head_lay->setContentsMargins(0, 0, 0, 0);
    head_lay->setSpacing(10);
    title_ = new QLabel{tr("Pictures"), head};
    title_->setObjectName("page-title");
    breadcrumb_ = new QLabel{head};
    breadcrumb_->setObjectName("hint");
    auto* upload = new QPushButton{tr("Add photos"), head};
    auto* folder_btn = new QPushButton{tr("New folder"), head};
    upload->setObjectName("ghost");
    folder_btn->setObjectName("ghost");
    head_lay->addWidget(title_);
    head_lay->addWidget(breadcrumb_, 1);
    head_lay->addWidget(folder_btn);
    head_lay->addWidget(upload);
    outer->addWidget(head);

    auto* scroll = new QScrollArea{this};
    scroll->setWidgetResizable(true);
    scroll->setStyleSheet("QScrollArea { border: none; background: transparent; }");
    grid_ = new QListWidget{scroll};
    grid_->setViewMode(QListWidget::IconMode);
    grid_->setIconSize(QSize{180, 180});
    grid_->setResizeMode(QListWidget::Adjust);
    grid_->setMovement(QListWidget::Static);
    grid_->setSpacing(10);
    scroll->setWidget(grid_);
    outer->addWidget(scroll, 1);

    connect(upload, &QPushButton::clicked, this, &PhotosPage::upload_files);
    connect(folder_btn, &QPushButton::clicked, this, &PhotosPage::new_folder);
    connect(grid_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const int index = grid_->row(item);
        if (index >= 0 && index < static_cast<int>(photos_.size())) {
            open_lightbox(index);
        }
    });
    connect(grid_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        // Folders navigate on double click; photos enlarge on single click.
        const QString id = item->data(Qt::UserRole).toString();
        const QString name = item->data(Qt::UserRole + 1).toString();
        if (!id.isEmpty()) {
            path_.push_back({id, name});
            load_folder();
        }
    });
}

void PhotosPage::open_space(const QString& space_id, const QString& space_name) {
    space_id_ = space_id;
    space_name_ = space_name;
    title_->setText(space_name_);
    path_.clear();
    load_folder();
}

void PhotosPage::load_folder() {
    const std::string sid = space_id_.toStdString();
    const std::optional<std::string> parent =
        path_.empty() ? std::optional<std::string>{}
                      : std::optional<std::string>{path_.back().id.toStdString()};
    QMetaObject::invokeMethod(worker_, [this, sid, parent]() {
        QString error;
        std::vector<ether::client::remote_node> children;
        try {
            children = worker_->api().list_children(sid, parent);
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, children]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            QString trail = tr("All photos");
            for (const auto& step : path_) {
                trail += QStringLiteral("  ›  ") + step.name;
            }
            breadcrumb_->setText(trail);

            grid_->clear();
            photos_.clear();
            // Folders first, then image files; non-image files are hidden.
            for (const auto& node : children) {
                if (!node.is_dir) {
                    continue;
                }
                auto* item = new QListWidgetItem{QString::fromStdString(node.name), grid_};
                item->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::FolderOpen));
                item->setData(Qt::UserRole, QString::fromStdString(node.id));
                item->setData(Qt::UserRole + 1, QString::fromStdString(node.name));
            }
            const int folder_count = grid_->count();
            for (const auto& node : children) {
                if (node.is_dir || !has_image_extension(QString::fromStdString(node.name))) {
                    continue;
                }
                auto* item = new QListWidgetItem{QString::fromStdString(node.name), grid_};
                item->setData(Qt::UserRole, QString{});
                const std::string nid = node.id;
                const int row = folder_count + static_cast<int>(photos_.size());
                fetch_thumb(worker_, this, nid, 256, [this, row](QPixmap pixmap) {
                    if (pixmap.isNull() || row >= grid_->count()) {
                        return;
                    }
                    QListWidgetItem* target = grid_->item(row);
                    if (target != nullptr) {
                        target->setIcon(QIcon{pixmap.scaled(
                            180, 180, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation)});
                    }
                });
                photos_.push_back(node);
            }
        });
    });
}

void PhotosPage::open_lightbox(int index) {
    auto* dlg = new QDialog{this};
    dlg->setWindowTitle(QString::fromStdString(photos_[static_cast<std::size_t>(index)].name));
    dlg->setMinimumSize(860, 620);
    auto* lay = new QVBoxLayout{dlg};
    lay->setSpacing(8);

    auto* image = new QLabel{dlg};
    image->setAlignment(Qt::AlignCenter);
    image->setMinimumSize(700, 480);
    image->setStyleSheet("background: #1E1410; border-radius: 10px;");

    auto* nav = new QWidget{dlg};
    auto* nav_lay = new QHBoxLayout{nav};
    nav_lay->setContentsMargins(0, 0, 0, 0);
    nav_lay->setSpacing(8);
    auto* prev = new QPushButton{tr("‹ Prev"), nav};
    auto* next = new QPushButton{tr("Next ›"), nav};
    auto* info = new QPushButton{tr("Info"), nav};
    auto* del = new QPushButton{tr("Delete"), nav};
    prev->setObjectName("ghost");
    next->setObjectName("ghost");
    info->setObjectName("ghost");
    del->setObjectName("ghost");
    nav_lay->addWidget(prev);
    nav_lay->addStretch(1);
    nav_lay->addWidget(info);
    nav_lay->addWidget(del);
    nav_lay->addStretch(1);
    nav_lay->addWidget(next);

    auto* details = new QTextEdit{dlg};
    details->setReadOnly(true);
    details->setVisible(false);
    details->setMaximumHeight(110);

    lay->addWidget(image, 1);
    lay->addWidget(details);
    lay->addWidget(nav);

    const int count = static_cast<int>(photos_.size());
    auto show_at = [this, dlg, image, details](int at) {
        const auto& photo = photos_[static_cast<std::size_t>(at)];
        dlg->setWindowTitle(QString::fromStdString(photo.name));
        image->setText(tr("Loading…"));
        image->setPixmap(QPixmap{});
        const std::string nid = photo.id;
        fetch_thumb(worker_, this, nid, 1024, [image](QPixmap pixmap) {
            if (pixmap.isNull()) {
                image->setText(QObject::tr("Not an image"));
                return;
            }
            image->setPixmap(
                pixmap.scaled(image->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
        });
        if (details->isVisible()) {
            QMetaObject::invokeMethod(worker_, [this, nid, details]() {
                QString error;
                std::optional<ether::client::remote_photo_meta> meta;
                try {
                    meta = worker_->api().photo_meta(nid);
                } catch (const std::exception& err) {
                    error = QString::fromLocal8Bit(err.what());
                }
                QMetaObject::invokeMethod(this, [details, error, meta]() {
                    if (details == nullptr) {
                        return;
                    }
                    if (!error.isEmpty()) {
                        details->setPlainText(error);
                        return;
                    }
                    if (!meta.has_value()) {
                        details->setPlainText(QObject::tr("No metadata for this photo."));
                        return;
                    }
                    QString text = QString("Taken: %1\nCamera: %2 %3\nSize: %4 × %5")
                                       .arg(QString::fromStdString(meta->taken_at),
                                            QString::fromStdString(meta->make),
                                            QString::fromStdString(meta->model))
                                       .arg(meta->width)
                                       .arg(meta->height);
                    if (meta->lat.has_value() && meta->lon.has_value()) {
                        text += QString("\nLocation: %1, %2").arg(*meta->lat).arg(*meta->lon);
                    }
                    details->setPlainText(text);
                });
            });
        }
    };

    connect(del, &QPushButton::clicked, this, [this, dlg, image]() {
        const QString name = image->windowTitle();
        if (QMessageBox::question(this, tr("Ether"), tr("Delete “%1”?").arg(name)) !=
            QMessageBox::Yes) {
            return;
        }
        // The node id is recovered from the photos_ entry the lightbox shows.
        const int at = current_lightbox_;
        if (at < 0 || at >= static_cast<int>(photos_.size())) {
            return;
        }
        const std::string nid = photos_[static_cast<std::size_t>(at)].id;
        QMetaObject::invokeMethod(worker_, [this, nid]() {
            QString failure;
            try {
                worker_->api().trash(nid);
            } catch (const std::exception& err) {
                failure = QString::fromLocal8Bit(err.what());
            }
            QMetaObject::invokeMethod(this, [this, failure]() {
                if (!failure.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), failure);
                }
            });
        });
        dlg->close();
    });

    int current = index;
    current_lightbox_ = current;
    show_at(current);
    connect(prev, &QPushButton::clicked, this, [&current, count, show_at, this]() {
        current = (current - 1 + count) % count;
        current_lightbox_ = current;
        show_at(current);
    });
    connect(next, &QPushButton::clicked, this, [&current, count, show_at, this]() {
        current = (current + 1) % count;
        current_lightbox_ = current;
        show_at(current);
    });
    connect(info, &QPushButton::clicked, this, [details, show_at, &current]() {
        details->setVisible(!details->isVisible());
        if (details->isVisible()) {
            show_at(current);
        }
    });

    dlg->exec();
    // Re-read the folder after closing: a delete may have changed the grid.
    load_folder();
}

void PhotosPage::upload_files() {
    const QStringList paths = QFileDialog::getOpenFileNames(this, tr("Add photos"));
    if (paths.isEmpty() || space_id_.isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    const std::optional<std::string> parent =
        path_.empty() ? std::optional<std::string>{}
                      : std::optional<std::string>{path_.back().id.toStdString()};
    QMetaObject::invokeMethod(worker_, [this, sid, parent, paths]() {
        QString error;
        for (const QString& p : paths) {
            try {
                worker_->api().upload_file(std::filesystem::path{p.toStdString()}, sid, parent,
                                           std::nullopt, std::nullopt);
            } catch (const std::exception& err) {
                error = QString::fromLocal8Bit(err.what());
                break;
            }
        }
        QMetaObject::invokeMethod(this, [this, error]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
            }
            load_folder();
        });
    });
}

void PhotosPage::new_folder() {
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New folder"), tr("Folder name"),
                                               QLineEdit::Normal, QString{}, &ok);
    if (!ok || name.trimmed().isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    const std::optional<std::string> parent =
        path_.empty() ? std::optional<std::string>{}
                      : std::optional<std::string>{path_.back().id.toStdString()};
    QMetaObject::invokeMethod(worker_, [this, sid, parent, name]() {
        QString error;
        try {
            worker_->api().mkdir(sid, parent, name.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
            }
            load_folder();
        });
    });
}
