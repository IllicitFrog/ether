#pragma once

#include <QJsonArray>
#include <QWidget>

class SyncWorker;

class QListWidget;
class QTreeWidget;

// Groups management: create/delete groups, add/remove members by email.
class GroupsPage : public QWidget {
    Q_OBJECT

  public:
    GroupsPage(SyncWorker* worker, QWidget* parent = nullptr);

    void reload();

  signals:
    void groups_listed(const QString& error, const QJsonArray& groups);
    void members_listed(const QString& error, const QJsonArray& members);
    void action_done(const QString& error, const QString& what);

  private:
    void load_members(const QString& group_id);
    void create_group();
    void delete_selected();
    void add_member();
    void remove_member();

    SyncWorker* worker_;
    QTreeWidget* groups_{nullptr};
    QListWidget* members_{nullptr};
    QString selected_group_;
};
