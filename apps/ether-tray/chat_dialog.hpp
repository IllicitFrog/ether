#pragma once

// Native chat window: conversations on the left, decrypted messages as chat
// bubbles on the right (mine right, theirs left, like the web), emoji picker
// and send at the bottom, and a New chat flow (domain → people → create).
// End-to-end encrypted like the web — the chat identity is loaded by
// unlocking the vault with the master password (the identity's private key is
// sealed under the vault key server-side).

#include <QTimer>
#include <QWidget>

#include <ether/client/api.hpp>
#include <ether/client/chat_crypto.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class QLineEdit;
class QListWidget;
class QPushButton;
class QScrollArea;
class QToolButton;
class QVBoxLayout;
class QLabel;

class ChatDialog : public QWidget {
    Q_OBJECT

  public:
    ChatDialog(ether::client::api_client& api, const QString& username, QWidget* parent = nullptr);
    // A server push pinged this dialog's conversation set (events socket).
    void push_refresh();

  protected:
    void showEvent(QShowEvent* event) override;

  private:
    // Identity loading: the chat private key is sealed under the vault key.
    void render_locked();
    void load_identity(const QString& password);
    void render_chat();
    void refresh();
    void refresh_messages();
    void send();
    QString convo_name(const ether::client::chat_conversation& convo) const;
    void ensure_key(const std::string& cid);
    void arm_poll();
    void check_chat_state();
    void show_send_error(const std::string& what);
    // New chat: domain → people → (resolve handles) → create → wrap a fresh
    // conversation key for every member.
    void create_chat();

    ether::client::api_client& api_;
    QString username_;
    std::string me_id_;
    std::optional<ether::client::chat_identity_row> identity_row_;
    std::optional<ether::client::vault_meta> meta_;
    std::vector<std::byte> identity_key_; // ECDH private key, PKCS8 DER
    bool identity_loaded_{false};
    bool refreshing_{false};
    std::vector<ether::client::chat_conversation> conversations_;
    std::string open_convo_;
    std::vector<ether::client::chat_message> message_rows_;
    // Unwrapped conversation keys, per conversation id.
    std::map<std::string, std::vector<std::byte>> conversation_keys_;
    std::map<std::string, bool> key_failed_;
    // Signature of the last rendered message set: identical rows are skipped
    // so the five-second poll does not reset bubble scrolling.
    QString rendered_key_;
    QTimer poll_;
    // widgets
    QWidget* locked_view_{nullptr};
    QWidget* chat_view_{nullptr};
    QLineEdit* password_{nullptr};
    QPushButton* unlock_btn_{nullptr};
    QLabel* error_{nullptr};
    QListWidget* convo_list_{nullptr};
    QPushButton* new_chat_btn_{nullptr};
    QScrollArea* messages_scroll_{nullptr};
    QWidget* messages_container_{nullptr};
    QVBoxLayout* messages_layout_{nullptr};
    QLineEdit* input_{nullptr};
    QToolButton* emoji_btn_{nullptr};
    QPushButton* send_btn_{nullptr};
    QLabel* header_{nullptr};
};
