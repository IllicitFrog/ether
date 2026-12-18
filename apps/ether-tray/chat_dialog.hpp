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

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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
    ChatDialog(std::unique_ptr<ether::client::api_client> api,
               std::unique_ptr<ether::client::api_client> bg, const QString& username,
               QWidget* parent = nullptr);
    ~ChatDialog() override;
    // A server push pinged this dialog's conversation set (events socket).
    void push_refresh();
    // Whether the events socket is connected: live push means the fallback
    // poll can idle at 30s; without it the poll stays the liveness path.
    void set_push_live(bool live);

  protected:
    void showEvent(QShowEvent* event) override;

  private:
    // Identity loading: the chat private key is sealed under the vault key.
    void render_locked();
    void load_identity(const QString& password);
    void render_chat();
    void refresh();
    void send();
    QString convo_name(const ether::client::chat_conversation& convo) const;
    QStringList member_names(const ether::client::chat_conversation& convo) const;
    QString members_line(const ether::client::chat_conversation& convo) const;
    void update_header();

    // Fetches run on one background thread against bg_; results come back
    // through queued invocations and the GUI thread only ever applies them.
    struct RefreshResult {
        bool ok = false;
        std::vector<ether::client::chat_conversation> conversations;
        std::string cid; // the open conversation the job targeted
        bool have_key_material = false;
        std::vector<ether::client::chat_key_bag> bags;
        std::vector<ether::client::chat_member_key> members;
        bool messages_ok = false;
        std::vector<ether::client::chat_message> messages;
    };
    void apply_refresh(const RefreshResult& result);
    void apply_key_material(const std::string& cid, const RefreshResult& result);
    void apply_messages(const std::string& cid,
                        const std::vector<ether::client::chat_message>& rows);
    void bg_run();
    void bg_post(std::function<void()> job);
    void arm_poll();
    void check_chat_state();
    void show_send_error(const std::string& what);
    // New chat: domain → people → (resolve handles) → create → wrap a fresh
    // conversation key for every member.
    void create_chat();

    // Owned here so the background thread (joined in the destructor) cannot
    // outlive the clients it uses.
    std::unique_ptr<ether::client::api_client> api_;
    std::unique_ptr<ether::client::api_client> bg_;
    QString username_;
    std::string me_id_;
    std::optional<ether::client::chat_identity_row> identity_row_;
    std::optional<ether::client::vault_meta> meta_;
    std::vector<std::byte> identity_key_; // ECDH private key, PKCS8 DER
    bool identity_loaded_{false};
    bool push_live_{false};
    std::vector<ether::client::chat_conversation> conversations_;
    std::string open_convo_;
    std::vector<ether::client::chat_message> message_rows_;
    // Unwrapped conversation keys, per conversation id and key era. A member
    // holds every era wrapped for them; sends go out under the newest.
    std::map<std::string, std::map<int, std::vector<std::byte>>> conversation_keys_;
    std::map<std::string, bool> key_failed_;
    // Signature of the last rendered message set: identical rows are skipped
    // so the five-second poll does not reset bubble scrolling.
    QString rendered_key_;
    QTimer poll_;
    // background fetch plumbing
    std::thread bg_thread_;
    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    std::deque<std::function<void()>> bg_jobs_;
    bool bg_stop_{false};
    std::atomic<bool> bg_busy_{false};
    std::atomic<bool> pending_refresh_{false};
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
