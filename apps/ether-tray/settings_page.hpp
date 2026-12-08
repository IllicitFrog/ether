#pragma once

#include <QWidget>

class SyncWorker;
class QScrollArea;
class QVBoxLayout;

// Per-user settings: change password, delete owned spaces (soft, with a
// recoverable grace window) and restore recently deleted ones.
class SettingsPage : public QWidget {
    Q_OBJECT

  public:
    explicit SettingsPage(SyncWorker* worker, QWidget* parent = nullptr);

    void reload();

  private:
    void change_password();
    void load_content();

    SyncWorker* worker_;
    QScrollArea* scroll_{nullptr};
    QWidget* container_{nullptr};
    QVBoxLayout* root_layout_{nullptr};
};
