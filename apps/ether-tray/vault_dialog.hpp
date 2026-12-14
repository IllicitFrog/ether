#pragma once

// Native vault window: unlock with the master password, search entries, copy
// username/password. The key never leaves this process; the dialog re-derives
// it from the password and auto-locks after five idle minutes, like the web.
// Crypto lives in ether/client/vault_crypto.hpp (same format as the web).

#include <QString>
#include <QTimer>
#include <QWidget>

#include <ether/client/api.hpp>

#include <memory>
#include <optional>
#include <vector>

class QLineEdit;
class QLabel;
class QTreeWidget;

struct VaultEntry {
    QString title;
    QString url;
    QString username;
    QString secret;
    QString notes;
};

class VaultDialog : public QWidget {
    Q_OBJECT

  public:
    VaultDialog(ether::client::api_client& api, const QString& username, QWidget* parent = nullptr);

  protected:
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    void render_locked();
    void unlock(const QString& password);
    void render_unlocked();
    void rebuild_rows();
    void copy(const QString& text, const QString& what);
    void arm_auto_lock();

    ether::client::api_client& api_;
    QString username_;
    std::optional<ether::client::vault_meta> meta_;
    std::vector<std::byte> key_;
    std::vector<VaultEntry> entries_;
    QTimer auto_lock_;
    // widgets
    QWidget* locked_view_{nullptr};
    QWidget* unlocked_view_{nullptr};
    QLineEdit* password_{nullptr};
    QLineEdit* search_{nullptr};
    QTreeWidget* rows_{nullptr};
    QLabel* error_{nullptr};
    QLabel* status_{nullptr};
    QLabel* reveal_{nullptr};
};
