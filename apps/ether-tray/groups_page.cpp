#include "groups_page.hpp"

#include "worker.hpp"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

GroupsPage::GroupsPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    auto* title = new QLabel{tr("Groups"), this};
    title->setObjectName("page-title");
    auto* hint = new QLabel{tr("Share spaces with several people at once"), this};
    hint->setObjectName("hint");

    groups_ = new QTreeWidget{this};
    groups_->setColumnCount(3);
    groups_->setHeaderLabels({tr("Group"), tr("Members"), tr("Role")});
    groups_->setRootIsDecorated(false);
    groups_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    groups_->header()->resizeSection(1, 90);

    auto* members_label = new QLabel{tr("Members"), this};
    members_label->setObjectName("hint");
    members_ = new QListWidget{this};
    members_->setEnabled(false);

    auto* create = new QPushButton{tr("New group"), this};
    auto* del = new QPushButton{tr("Delete group"), this};
    del->setObjectName("ghost");
    auto* add_member = new QPushButton{tr("Add member"), this};
    auto* remove_member = new QPushButton{tr("Remove"), this};
    remove_member->setObjectName("ghost");

    auto* left = new QVBoxLayout{};
    left->addWidget(create);
    left->addWidget(del);
    left->addStretch(1);
    auto* right = new QVBoxLayout{};
    right->addWidget(members_label);
    right->addSpacing(4);
    right->addWidget(add_member);
    right->addWidget(remove_member);
    right->addStretch(1);

    auto* columns = new QHBoxLayout{};
    columns->addWidget(groups_, 3);
    columns->addLayout(left, 1);
    columns->addWidget(members_, 2);
    columns->addLayout(right, 1);

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(title);
    layout->addWidget(hint);
    layout->addSpacing(6);
    layout->addLayout(columns, 1);

    connect(create, &QPushButton::clicked, this, &GroupsPage::create_group);
    connect(del, &QPushButton::clicked, this, &GroupsPage::delete_selected);
    connect(add_member, &QPushButton::clicked, this, &GroupsPage::add_member);
    connect(remove_member, &QPushButton::clicked, this, &GroupsPage::remove_member);

    connect(groups_, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* row, QTreeWidgetItem*) {
                if (row == nullptr) {
                    selected_group_.clear();
                    members_->clear();
                    members_->setEnabled(false);
                    return;
                }
                selected_group_ = row->data(0, Qt::UserRole).toString();
                members_->setEnabled(row->data(1, Qt::UserRole).toBool());
                load_members(selected_group_);
            });

    connect(this, &GroupsPage::groups_listed, this,
            [this](const QString& error, const QJsonArray& groups) {
                if (!error.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), error);
                    return;
                }
                groups_->clear();
                members_->clear();
                for (const auto& value : groups) {
                    const QJsonObject group = value.toObject();
                    auto* row = new QTreeWidgetItem{groups_};
                    row->setText(0, group["name"].toString());
                    row->setText(1, QString::number(static_cast<int>(group["members"].toDouble())));
                    row->setText(2, group["owned"].toBool() ? tr("owner") : tr("member"));
                    row->setData(0, Qt::UserRole, group["id"].toString());
                    row->setData(1, Qt::UserRole, group["owned"].toBool());
                }
            });

    connect(this, &GroupsPage::members_listed, this,
            [this](const QString& error, const QJsonArray& members) {
                if (!error.isEmpty()) {
                    return;
                }
                members_->clear();
                for (const auto& value : members) {
                    const QJsonObject member = value.toObject();
                    auto* item = new QListWidgetItem{member["email"].toString(), members_};
                    item->setData(Qt::UserRole, member["user_id"].toString());
                }
            });

    connect(this, &GroupsPage::action_done, this,
            [this](const QString& error, const QString& what) {
                if (!error.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), what + ": " + error);
                }
                reload();
            });
}

void GroupsPage::reload() {
    QMetaObject::invokeMethod(worker_, [this]() {
        QString error;
        QJsonArray payload;
        try {
            for (const auto& group : worker_->api().list_groups()) {
                payload.append(QJsonObject{{"id", QString::fromStdString(group.id)},
                                           {"name", QString::fromStdString(group.name)},
                                           {"owned", group.owned},
                                           {"members", static_cast<double>(group.members)}});
            }
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit groups_listed(error, payload);
    });
}

void GroupsPage::load_members(const QString& group_id) {
    QMetaObject::invokeMethod(worker_, [this, group_id]() {
        QString error;
        QJsonArray payload;
        try {
            for (const auto& member : worker_->api().list_group_members(group_id.toStdString())) {
                payload.append(QJsonObject{{"user_id", QString::fromStdString(member.user_id)},
                                           {"email", QString::fromStdString(member.email)}});
            }
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit members_listed(error, payload);
    });
}

void GroupsPage::create_group() {
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New group"), tr("Group name"),
                                               QLineEdit::Normal, QString{}, &ok);
    if (!ok || name.trimmed().isEmpty()) {
        return;
    }
    QMetaObject::invokeMethod(worker_, [this, name]() {
        QString error;
        try {
            worker_->api().create_group(name.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("create group"));
    });
}

void GroupsPage::delete_selected() {
    QTreeWidgetItem* row = groups_->currentItem();
    if (row == nullptr) {
        return;
    }
    if (QMessageBox::question(this, tr("Ether"), tr("Delete group “%1”?").arg(row->text(0))) !=
        QMessageBox::Yes) {
        return;
    }
    const QString group_id = row->data(0, Qt::UserRole).toString();
    QMetaObject::invokeMethod(worker_, [this, group_id]() {
        QString error;
        try {
            worker_->api().delete_group(group_id.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("delete group"));
    });
}

void GroupsPage::add_member() {
    if (selected_group_.isEmpty()) {
        return;
    }
    bool ok = false;
    const QString email = QInputDialog::getText(this, tr("Add member"), tr("User email"),
                                                QLineEdit::Normal, QString{}, &ok);
    if (!ok || email.trimmed().isEmpty()) {
        return;
    }
    const QString group_id = selected_group_;
    QMetaObject::invokeMethod(worker_, [this, group_id, email]() {
        QString error;
        try {
            worker_->api().add_group_member(group_id.toStdString(), email.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("add member"));
    });
}

void GroupsPage::remove_member() {
    QListWidgetItem* item = members_->currentItem();
    if (item == nullptr || selected_group_.isEmpty()) {
        return;
    }
    const QString group_id = selected_group_;
    const QString user_id = item->data(Qt::UserRole).toString();
    QMetaObject::invokeMethod(worker_, [this, group_id, user_id]() {
        QString error;
        try {
            worker_->api().remove_group_member(group_id.toStdString(), user_id.toStdString());
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        emit action_done(error, tr("remove member"));
    });
}
