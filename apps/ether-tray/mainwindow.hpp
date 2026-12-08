#pragma once

#include <QJsonObject>
#include <QMainWindow>
#include <QMap>

#include <ether/client/api.hpp>

#include "admin_page.hpp"
#include "board_page.hpp"
#include "browser_page.hpp"
#include "groups_page.hpp"
#include "photos_page.hpp"
#include "settings_page.hpp"
#include "sync_page.hpp"

class QListWidget;
class QStackedWidget;
class SyncWorker;

// The client shell: warm sidebar with spaces, groups and folder sync, and a
// stacked main area. API calls execute on the sync worker's thread.
class MainWindow : public QMainWindow {
    Q_OBJECT

  public:
    MainWindow(QString host, QString port, QString token, QString email, SyncWorker* worker,
               bool tls = false, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  signals:
    void spaces_changed();
    void bind_requested(const QString& space_id, const QString& space_name, const QString& folder);
    void unbind_requested(const QString& space_id);
    void sync_now_requested();
    void pause_toggled(bool paused);

  private:
    void refresh_spaces();
    void create_space();
    // Opens a space with the page matching its native kind.
    void open_kind_space(const QString& kind, const QString& space_id, const QString& space_name);
    void show_page(int index);

    QString host_;
    QString port_;
    QString token_;
    QString email_;
    bool tls_{false};
    SyncWorker* worker_;
    QListWidget* spaces_{nullptr};
    QMap<QString, QString> spaces_kinds_;
    QStackedWidget* stack_{nullptr};
    BrowserPage* browser_{nullptr};
    PhotosPage* photos_page_{nullptr};
    BoardPage* board_page_{nullptr};
    AdminPage* admin_page_{nullptr};
    SettingsPage* settings_page_{nullptr};
    GroupsPage* groups_page_{nullptr};
    SyncPage* sync_page_{nullptr};
};
