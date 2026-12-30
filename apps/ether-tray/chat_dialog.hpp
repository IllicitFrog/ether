#pragma once

// Native chat window: conversations on the left, decrypted messages as chat
// bubbles on the right (mine right, theirs left, like the web), emoji picker,
// attachments and send at the bottom, and a New chat flow (domain → people →
// create). End-to-end encrypted like the web — the chat identity is loaded by
// unlocking the vault with the master password (the identity's private key is
// sealed under the vault key server-side).

#include <QByteArray>
#include <QString>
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
#include <set>
#include <string>
#include <thread>
#include <vector>

class CallManager;
class QLineEdit;
class QListWidget;
class QPushButton;
class QScrollArea;
class QStackedWidget;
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
    // Contacts hands a linked account over: open (or dedupe to) the DM and
    // land inside it. Shows the unlock prompt when the chat is locked.
    void open_dm_with(const std::string& user_id);
    // Whether this account has a chat key that still needs the vault unlock.
    // False once unlocked — and for accounts without a chat key at all, so
    // they are never prompted.
    bool needs_unlock();
    // The small standalone unlock prompt (the only unlock UI): returns
    // whether the chat ended up unlocked.
    bool prompt_unlock();
    // Attempts the vault unlock; false + |error| on failure. Initializes the
    // whole chat (rendering, poll, era keys) even while the dialog is hidden.
    bool unlock_with(const QString& password, QString* error);
    // Call support: the call manager needs eras, rosters and names for
    // conversations this dialog may never have opened.
    void fetch_keys_for(
        const std::string& cid,
        const std::function<void(const std::map<int, std::vector<std::byte>>& eras)>& done);
    std::optional<QString> conversation_name(const std::string& cid) const;
    std::vector<std::string> conversation_members(const std::string& cid) const;
    // A member's username within one conversation (video tile labels).
    QString member_name(const std::string& cid, const std::string& user_id) const;
    void set_call_manager(CallManager* manager);
    // The call stage rides as the right pane's second page; the manager
    // builds it and hands it over (the stack takes ownership).
    void attach_call_view(QWidget* view);
    // The stage is local to its conversation: the pane shows it only while
    // the open conversation is the one being called, so other chats stay
    // readable (and answerable) mid-call.
    void update_call_pane();
    // An accepted incoming ring lands here even if chat was closed at ring
    // time: surface the window and land inside the calling conversation.
    void present_call(const std::string& cid);

  protected:
    void showEvent(QShowEvent* event) override;
    // Closing chat mid-call hangs up (web parity: leaving messages ends the
    // call) so no live mic or camera hides behind a closed window.
    void closeEvent(QCloseEvent* event) override;
    // Paste on the message input: a clipboard image or copied file becomes
    // the pending attachment instead of text.
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    // Identity loading: the chat private key is sealed under the vault key.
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
        // Attachment ciphertext for messages the cache has not decrypted yet;
        // decryption happens on the GUI thread where the era keys live.
        std::map<std::string, ether::client::chat_attachment_data> attachments;
    };
    void apply_refresh(const RefreshResult& result);
    void apply_key_material(const std::string& cid, const RefreshResult& result);
    void
    apply_messages(const std::string& cid, const std::vector<ether::client::chat_message>& rows,
                   const std::map<std::string, ether::client::chat_attachment_data>& attachments);
    void bg_run();
    void bg_post(std::function<void()> job);
    void arm_poll();
    // Why the chat cannot unlock yet ('' when it can).
    QString locked_reason();
    void show_send_error(const std::string& what);
    void show_call_page(bool call);
    // Pin the message list to its latest after the layout settles (twice:
    // word-wrapped bubbles reflow over two layout flushes).
    void scroll_to_latest_soon();
    // New chat: domain → people → (resolve handles) → create → wrap a fresh
    // conversation key for every member.
    void create_chat();
    // Seeds era 0 for a bare conversation (shared by the picker and DM opens).
    void ensure_seeded_era(const ether::client::chat_conversation& convo);
    CallManager* call_manager_{nullptr};
    // The composer's pending attachment: picked via the attach button or a
    // clipboard paste; sealed and uploaded at send time.
    struct pending_attachment {
        QString name;
        QString mime;
        QByteArray bytes;
    };
    bool grab_clipboard_attachment();
    void set_pending_file(const QString& path);
    void set_pending(const QString& name, const QString& mime, const QByteArray& bytes);
    void render_pending();
    // One attachment inside a bubble: images inline, other files a download
    // chip, sealed or corrupt ones a locked name (mirrors the web).
    QWidget* attachment_row(const ether::client::chat_message& message);
    // Aids that need no fetch: cached, failed, or sealed with no era held.
    std::set<std::string> settled_attachment_ids() const;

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
    // The composer's pending attachment, cleared when the send lands.
    std::optional<pending_attachment> pending_att_;
    // Decrypted attachment bytes by attachment id; aids that failed to
    // decrypt are remembered so a steady-state poll stops refetching them.
    std::map<std::string, QByteArray> attachment_bytes_;
    std::set<std::string> attachment_failed_;
    // Unwrapped conversation keys, per conversation id and key era. A member
    // holds every era wrapped for them; sends go out under the newest.
    std::map<std::string, std::map<int, std::vector<std::byte>>> conversation_keys_;
    std::map<std::string, bool> key_failed_;
    // Signature of the last rendered message set: identical rows are skipped
    // so the five-second poll does not reset bubble scrolling.
    QString rendered_key_;
    // Opening a conversation (or the dialog) always lands on the latest
    // message; apply_messages consumes this once per open.
    bool open_at_bottom_{false};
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
    QWidget* chat_view_{nullptr};
    QLabel* empty_state_{nullptr};
    QListWidget* convo_list_{nullptr};
    QPushButton* new_chat_btn_{nullptr};
    QScrollArea* messages_scroll_{nullptr};
    QWidget* messages_container_{nullptr};
    QVBoxLayout* messages_layout_{nullptr};
    QLineEdit* input_{nullptr};
    QToolButton* emoji_btn_{nullptr};
    QToolButton* attach_btn_{nullptr};
    QPushButton* send_btn_{nullptr};
    QToolButton* jump_btn_{nullptr};
    QLabel* header_{nullptr};
    QStackedWidget* call_stack_{nullptr};
    QToolButton* phone_btn_{nullptr};
    QToolButton* video_btn_{nullptr};
    QWidget* pending_row_{nullptr};
    QLabel* pending_label_{nullptr};
    bool jump_lit_{false};

    bool at_bottom() const;
    void update_jump_btn();
};
