#include "sync_dialog.hpp"

#include <QBrush>
#include <QColor>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QMessageBox>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <ether/client/api.hpp>

SyncDialog::SyncDialog(const QString& host, const QString& port, const QString& token, bool tls,
                       QWidget* parent)
    : QDialog{parent}, host_{host}, port_{port}, token_{token}, tls_{tls} {
    setWindowTitle(tr("Folder sync"));
    resize(700, 380);

    tree_ = new QTreeWidget{this};
    tree_->setColumnCount(4);
    tree_->setHeaderLabels({tr("Space"), tr("Folder"), tr("Status"), tr("Last pass")});
    tree_->setRootIsDecorated(false);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->resizeSection(0, 160);
    tree_->header()->resizeSection(1, 220);
    tree_->header()->resizeSection(2, 150);
    tree_->header()->setSectionResizeMode(3, QHeaderView::Stretch);

    auto* add = new QPushButton(tr("Add space folder…"), this);
    auto* remove = new QPushButton(tr("Unbind"), this);
    remove->setObjectName("ghost");
    pause_button_ = new QPushButton(tr("Pause syncing"), this);
    pause_button_->setObjectName("ghost");
    pause_button_->setCheckable(true);
    auto* sync_now = new QPushButton(tr("Sync now"), this);
    auto* close = new QPushButton(tr("Close"), this);
    close->setObjectName("ghost");

    auto* buttons = new QHBoxLayout{};
    buttons->addWidget(add);
    buttons->addWidget(remove);
    buttons->addStretch(1);
    buttons->addWidget(pause_button_);
    buttons->addWidget(sync_now);
    buttons->addWidget(close);

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(tree_, 1);
    layout->addSpacing(8);
    layout->addLayout(buttons);

    connect(add, &QPushButton::clicked, this, &SyncDialog::add_binding);
    connect(remove, &QPushButton::clicked, this, [this]() {
        QTreeWidgetItem* selected = tree_->currentItem();
        if (selected == nullptr) {
            return;
        }
        emit unbind_requested(selected->data(0, Qt::UserRole).toString());
    });
    connect(pause_button_, &QPushButton::toggled, this, [this](bool paused) {
        pause_button_->setText(paused ? tr("Resume syncing") : tr("Pause syncing"));
        emit pause_toggled(paused);
    });
    connect(sync_now, &QPushButton::clicked, this, &SyncDialog::sync_now_requested);
    connect(close, &QPushButton::clicked, this, &QDialog::close);
}

void SyncDialog::refresh_bindings(const QJsonObject& state) {
    const bool paused = state["paused"].toBool();
    if (pause_button_->isChecked() != paused) {
        pause_button_->blockSignals(true);
        pause_button_->setChecked(paused);
        pause_button_->setText(paused ? tr("Resume syncing") : tr("Pause syncing"));
        pause_button_->blockSignals(false);
    }
    tree_->clear();
    for (const auto& value : state["bindings"].toArray()) {
        const QJsonObject binding = value.toObject();
        QString status;
        if (!binding["error"].toString().isEmpty()) {
            status = tr("error: %1").arg(binding["error"].toString());
        } else if (binding["busy"].toBool()) {
            status = tr("syncing…");
        } else {
            status = tr("up to date (%1↑ %2↓)")
                         .arg(static_cast<int>(binding["pushed"].toDouble()))
                         .arg(static_cast<int>(binding["pulled"].toDouble()));
        }
        auto* row = new QTreeWidgetItem{tree_};
        row->setText(0, binding["space_name"].toString());
        row->setText(1, binding["folder"].toString());
        row->setText(2, status);
        row->setText(3, binding["last_pass"].toString());
        row->setToolTip(2, tr("%1 chunks uploaded, %2 deduplicated")
                               .arg(static_cast<int>(binding["uploaded"].toDouble()))
                               .arg(static_cast<int>(binding["deduped"].toDouble())));
        row->setData(0, Qt::UserRole, binding["space_id"].toString());
        if (!binding["error"].toString().isEmpty()) {
            row->setForeground(2, QBrush{QColor{"#D92B2B"}});
        }
    }
}

void SyncDialog::add_binding() {
    ether::client::api_client api{host_.toStdString(), port_.toStdString(), tls_, false};
    api.set_token(token_.toStdString());
    std::vector<ether::client::remote_space> spaces;
    try {
        spaces = api.list_spaces();
    } catch (const std::exception& err) {
        QMessageBox::warning(this, tr("Ether"), QString::fromLocal8Bit(err.what()));
        return;
    }
    QStringList names;
    for (const auto& space : spaces) {
        // Only folder-shaped kinds make sense on disk; board, calendar and
        // recipe spaces are database-backed pages, not file trees.
        if (space.kind != "files" && space.kind != "gallery" && space.kind != "office") {
            continue;
        }
        names << QString::fromStdString(space.name);
    }
    if (names.isEmpty()) {
        QMessageBox::information(this, tr("Bind a space"),
                                 tr("No syncable spaces yet — folder sync covers files, gallery "
                                    "and office spaces."));
        return;
    }
    bool ok = false;
    const QString chosen =
        QInputDialog::getItem(this, tr("Bind a space"), tr("Space"), names, 0, false, &ok);
    if (!ok || chosen.isEmpty()) {
        return;
    }
    const QString folder = QFileDialog::getExistingDirectory(this, tr("Folder to sync"));
    if (folder.isEmpty()) {
        return;
    }
    for (const auto& space : spaces) {
        if (QString::fromStdString(space.name) == chosen) {
            emit bind_requested(QString::fromStdString(space.id), chosen, folder);
            return;
        }
    }
}
