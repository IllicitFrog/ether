#include "browser_page.hpp"

#include "worker.hpp"

#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

QJsonArray nodes_to_json(const std::vector<ether::client::remote_node>& nodes) {
    QJsonArray out;
    for (const auto& node : nodes) {
        QJsonObject obj;
        obj["id"] = QString::fromStdString(node.id);
        obj["name"] = QString::fromStdString(node.name);
        obj["is_dir"] = node.is_dir;
        obj["size"] = static_cast<double>(node.size);
        obj["version"] = QString::fromStdString(node.current_version_id.value_or(""));
        out.append(obj);
    }
    return out;
}

} // namespace

QString human_size(std::int64_t bytes) {
    if (bytes < 1024) {
        return QString::number(bytes) + " B";
    }
    static const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = -1;
    do {
        value /= 1024.0;
        ++unit;
    } while (value >= 1024.0 && unit < 3);
    return QString::number(value, 'f', value >= 10 ? 0 : 1) + " " + units[unit];
}

BrowserPage::BrowserPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    auto* title = new QLabel{tr("Files"), this};
    title->setObjectName("page-title");

    tree_ = new QTreeWidget{this};
    tree_->setColumnCount(3);
    tree_->setHeaderLabels({tr("Name"), tr("Size"), tr("Node")});
    tree_->setRootIsDecorated(false);
    tree_->header()->resizeSection(0, 320);
    tree_->header()->resizeSection(1, 110);
    tree_->header()->setSectionResizeMode(2, QHeaderView::Stretch);
    tree_->setColumnHidden(2, true);

    auto* up = new QPushButton{tr("Up"), this};
    up->setObjectName("ghost");
    auto* mkdir_button = new QPushButton{tr("New folder"), this};
    mkdir_button->setObjectName("ghost");
    auto* upload_button = new QPushButton{tr("Upload"), this};
    auto* download_button = new QPushButton{tr("Download"), this};
    download_button->setObjectName("ghost");
    auto* trash_button = new QPushButton{tr("Trash"), this};
    trash_button->setObjectName("ghost");

    toolbar_ = new QWidget{this};
    auto* buttons = new QHBoxLayout{toolbar_};
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->addWidget(up);
    buttons->addWidget(mkdir_button);
    buttons->addStretch(1);
    buttons->addWidget(upload_button);
    buttons->addWidget(download_button);
    buttons->addWidget(trash_button);
    toolbar_->hide();

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(title);
    layout->addWidget(toolbar_);
    layout->addWidget(tree_, 1);

    connect(up, &QPushButton::clicked, this, &BrowserPage::go_up);
    connect(mkdir_button, &QPushButton::clicked, this, &BrowserPage::mkdir);
    connect(upload_button, &QPushButton::clicked, this, &BrowserPage::upload);
    connect(download_button, &QPushButton::clicked, this, &BrowserPage::download_selected);
    connect(trash_button, &QPushButton::clicked, this, &BrowserPage::trash_selected);

    connect(tree_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* row, int) {
        if (row->data(1, Qt::UserRole).toBool()) {
            enter_dir(row->data(0, Qt::UserRole).toString(), row->text(0));
        }
    });

    connect(this, &BrowserPage::listed, this,
            [this](const QString& error, const QJsonArray& nodes) {
                if (!error.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), error);
                    return;
                }
                tree_->clear();
                for (const auto& value : nodes) {
                    const QJsonObject node = value.toObject();
                    auto* row = new QTreeWidgetItem{tree_};
                    row->setText(0, node["name"].toString());
                    row->setText(1, node["is_dir"].toBool() ? "—"
                                                            : human_size(static_cast<std::int64_t>(
                                                                  node["size"].toDouble())));
                    row->setData(0, Qt::UserRole, node["id"].toString());
                    row->setData(1, Qt::UserRole, node["is_dir"].toBool());
                    row->setData(2, Qt::UserRole, node["version"].toString());
                    row->setIcon(0, node["is_dir"].toBool()
                                        ? style()->standardIcon(QStyle::SP_DirIcon)
                                        : style()->standardIcon(QStyle::SP_FileIcon));
                }
            });

    connect(this, &BrowserPage::action_done, this,
            [this](const QString& error, const QString& what) {
                if (!error.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), what + ": " + error);
                } else {
                    refresh();
                }
            });
}

void BrowserPage::open_space(const QString& space_id, const QString& space_name) {
    space_id_ = space_id;
    space_name_ = space_name;
    stack_.clear();
    findChild<QLabel*>()->setText(space_name);
    toolbar_->show();
    refresh();
}

void BrowserPage::refresh() {
    if (space_id_.isEmpty()) {
        return;
    }
    const QString sid = space_id_;
    const QString parent = stack_.empty() ? QString{} : stack_.back().id;
    QMetaObject::invokeMethod(worker_, [this, sid, parent]() {
        QString error;
        QJsonArray payload;
        try {
            const std::optional<std::string> parent_id =
                parent.isEmpty() ? std::nullopt : std::optional{parent.toStdString()};
            payload = nodes_to_json(worker_->api().list_children(sid.toStdString(), parent_id));
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit listed(error, payload);
    });
}

void BrowserPage::enter_dir(const QString& node_id, const QString& name) {
    stack_.push_back({node_id, name});
    refresh();
}

void BrowserPage::go_up() {
    if (!stack_.empty()) {
        stack_.pop_back();
        refresh();
    }
}

void BrowserPage::upload() {
    const QStringList picked = QFileDialog::getOpenFileNames(
        this, tr("Upload to %1").arg(space_name_), QString{}, QString{}, nullptr,
        QFileDialog::Options{QFileDialog::DontResolveSymlinks});
    for (const QString& path : picked) {
        const QString sid = space_id_;
        const QString parent = stack_.empty() ? QString{} : stack_.back().id;
        QMetaObject::invokeMethod(worker_, [this, sid, parent, path]() {
            QString error;
            try {
                const std::optional<std::string> parent_id =
                    parent.isEmpty() ? std::nullopt : std::optional{parent.toStdString()};
                worker_->api().upload_file(std::filesystem::path{path.toStdWString()},
                                           sid.toStdString(), parent_id, std::nullopt,
                                           std::nullopt);
            } catch (const std::exception& err) {
                error = QString::fromLocal8Bit(err.what());
            }
            emit action_done(error, tr("upload %1").arg(QFileInfo{path}.fileName()));
        });
    }
}

void BrowserPage::download_selected() {
    QTreeWidgetItem* row = tree_->currentItem();
    if (row == nullptr || row->data(1, Qt::UserRole).toBool()) {
        return;
    }
    const QString suggested =
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation) + "/" + row->text(0);
    const QString target = QFileDialog::getSaveFileName(this, tr("Download"), suggested);
    if (target.isEmpty()) {
        return;
    }
    const QString node_id = row->data(0, Qt::UserRole).toString();
    QMetaObject::invokeMethod(worker_, [this, node_id, target]() {
        QString error;
        try {
            const auto bytes = worker_->api().download(node_id.toStdString());
            QSaveFile file{target};
            if (!file.open(QIODevice::WriteOnly)) {
                error = tr("cannot write %1").arg(target);
            } else {
                file.write(reinterpret_cast<const char*>(bytes.data()),
                           static_cast<qint64>(bytes.size()));
                if (!file.commit()) {
                    error = tr("write failed");
                }
            }
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("download"));
    });
}

void BrowserPage::mkdir() {
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New folder"), tr("Folder name"),
                                               QLineEdit::Normal, QString{}, &ok);
    if (!ok || name.trimmed().isEmpty()) {
        return;
    }
    const QString sid = space_id_;
    const QString parent = stack_.empty() ? QString{} : stack_.back().id;
    QMetaObject::invokeMethod(worker_, [this, sid, parent, name]() {
        QString error;
        try {
            const std::optional<std::string> parent_id =
                parent.isEmpty() ? std::nullopt : std::optional{parent.toStdString()};
            worker_->api().mkdir(sid.toStdString(), parent_id, name.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("new folder"));
    });
}

void BrowserPage::trash_selected() {
    QTreeWidgetItem* row = tree_->currentItem();
    if (row == nullptr) {
        return;
    }
    if (QMessageBox::question(this, tr("Ether"), tr("Move “%1” to trash?").arg(row->text(0))) !=
        QMessageBox::Yes) {
        return;
    }
    const QString node_id = row->data(0, Qt::UserRole).toString();
    QMetaObject::invokeMethod(worker_, [this, node_id]() {
        QString error;
        try {
            worker_->api().trash(node_id.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("trash"));
    });
}
