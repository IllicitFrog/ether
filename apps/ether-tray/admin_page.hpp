#pragma once

#include <QWidget>

class SyncWorker;
class QScrollArea;
class QVBoxLayout;
class QTableWidget;

// Admin console page: stats cards, users & quotas, plugin management and the
// audit log. Only useful with an admin token; the server enforces the role.
class AdminPage : public QWidget {
    Q_OBJECT

  public:
    explicit AdminPage(SyncWorker* worker, QWidget* parent = nullptr);

    void reload();

  private:
    void admin_get(const char* path, void (AdminPage::*on_success)(const QByteArray&));
    void load_all();
    void show_stats(const QByteArray& body);
    void show_users(const QByteArray& body);
    void show_plugins(const QByteArray& body);
    void show_audit(const QByteArray& body);

    SyncWorker* worker_;
    QScrollArea* scroll_{nullptr};
    QWidget* container_{nullptr};
    QVBoxLayout* root_layout_{nullptr};
};
