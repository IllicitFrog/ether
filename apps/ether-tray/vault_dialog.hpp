#pragma once

// Native vault window: unlock with the master password, browse entries inside
// encrypted folders, copy username/password, and create/edit/delete entries.
// The key never leaves this process; the dialog re-derives it from the
// password and auto-locks after five idle minutes, like the web. Folder and
// entry contents are sealed under the vault key exactly like the web writes
// them, so the server still learns nothing.
// Crypto lives in ether/client/vault_crypto.hpp (same format as the web).

#include <QMenu>
#include <QString>
#include <QTimer>
#include <QToolButton>
#include <QWidget>

#include <ether/client/api.hpp>

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

class QLineEdit;
class QLabel;
class QPushButton;
class QTreeWidget;

struct VaultEntry {
    QString item_id;   // server uuid — the handle for moves/edits
    QString folder_id; // '' when unfiled
    QString title;
    QString url;
    QString username;
    QString secret;
    QString notes;
    QString sealed_blob; // echoed back on move/edit; the route rewrites them
    QString sealed_iv;
};

struct VaultFolder {
    QString id;
    QString name;
};

class VaultDialog : public QWidget {
    Q_OBJECT

  public:
    VaultDialog(ether::client::api_client& api, const QString& username, QWidget* parent = nullptr);
    ~VaultDialog() override;

  protected:
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    void render_locked();
    void unlock(const QString& password);
    void render_unlocked();
    void load_vault_data();
    void reload_after_write();
    void rebuild_rows();
    int selected_entry_index() const;
    QString selected_folder_id() const;
    void restore_selection(const QString& entry_id, const QString& folder_id);
    void create_folder();
    void rename_folder();
    void delete_folder();
    void move_selected(const QString& folder_id);
    // Modal title/url/user/password/notes form; nullopt on cancel. The folder
    // combo rides on the returned entry's folder_id.
    std::optional<VaultEntry> entry_form(const VaultEntry* existing);
    void create_entry();
    void edit_entry();
    void delete_entry();
    void copy(const QString& text, const QString& what);
    void arm_auto_lock();
    void check_vault_state();
    // One bg worker keeps PBKDF2 off the GUI thread; the single-slot shape of
    // ChatDialog's job queue, minus the deque this dialog doesn't need.
    void bg_run();
    void bg_post(std::function<void()> job);

    ether::client::api_client& api_;
    QString username_;
    std::optional<ether::client::vault_meta> meta_;
    std::vector<std::byte> key_;
    std::vector<VaultFolder> folders_;
    std::vector<VaultEntry> entries_;
    QTimer auto_lock_;
    std::thread bg_thread_;
    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    std::function<void()> bg_job_;
    bool bg_stop_{false};
    // widgets
    QWidget* locked_view_{nullptr};
    QWidget* unlocked_view_{nullptr};
    QLineEdit* password_{nullptr};
    QPushButton* unlock_btn_{nullptr};
    QLineEdit* search_{nullptr};
    QTreeWidget* rows_{nullptr};
    QLabel* error_{nullptr};
    QLabel* status_{nullptr};
    QLabel* reveal_{nullptr};
    QPushButton* copy_user_btn_{nullptr};
    QPushButton* copy_secret_btn_{nullptr};
    QPushButton* reveal_btn_{nullptr};
    QPushButton* edit_btn_{nullptr};
    QPushButton* delete_entry_btn_{nullptr};
    QPushButton* rename_folder_btn_{nullptr};
    QPushButton* delete_folder_btn_{nullptr};
    QToolButton* move_btn_{nullptr};
    QMenu* move_menu_{nullptr};
};
