#include "chat_dialog.hpp"

#include <QComboBox>
#include <QDate>
#include <QDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <ether/client/vault_crypto.hpp>

#include "tray_theme.h"

namespace {

// Fallback cadences: with the events socket live, push delivers arrivals
// and the poll is just a 30s safety net; without push (old server, socket
// down) the poll is the only liveness path and stays at the snappy 5s.
constexpr auto kPushPollMs = 30000;
constexpr auto kNoPushPollMs = 5000;

// The picker's emoji set: everyday faces, gestures, hearts and a few scene
// props. Plain unicode — the bubble QLabels render them natively.
const char* const kEmoji[] = {
    "😀", "😃", "😄", "😁", "😆", "😅", "🤣", "😂", "🙂", "😉", "😊", "😍", "🥰", "😘", "🤔", "🤨",
    "😐", "😴", "🤤", "😪", "🤯", "🥳", "😎", "🤓", "😭", "😢", "😤", "😡", "👀", "👋", "🤙", "👌",
    "✌️",  "🤞", "🤟", "🤘", "👍", "👎", "👏", "🙌", "🙏", "💪", "❤️",  "🧡", "💛", "💚", "💙", "💜",
    "🔥", "✨", "🎉", "🎊", "💯", "✅", "❌", "⚡", "🍕", "🍺", "☕", "🎂", "🎁", "🐱", "🐶", "🚀",
};

// "2026-12-13 21:04:55.123-06" → "21:04" (today) or "12-11 21:04" (older).
QString short_time(const std::string& created_at) {
    const QString raw = QString::fromStdString(created_at);
    const QString date = raw.section(' ', 0, 0);
    const QString time = raw.section(' ', 1, 1).section(':', 0, 1);
    if (date == QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd"))) {
        return time;
    }
    const QStringList yearless = date.split('-').mid(1);
    return QStringLiteral("%1 %2").arg(yearless.join('-'), time);
}

// 32 random bytes for a brand-new conversation key.
std::vector<std::byte> random_conversation_key() {
    std::vector<std::byte> key(32);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(key.data()), 8);
    return key;
}

} // namespace

ChatDialog::ChatDialog(std::unique_ptr<ether::client::api_client> api,
                       std::unique_ptr<ether::client::api_client> bg, const QString& username,
                       QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{std::move(api)}, bg_{std::move(bg)}, username_{username} {
    setStyleSheet(tray_theme::style_sheet());
    setWindowTitle(tr("Ether chat — %1").arg(username_));
    resize(860, 560);
    poll_.setInterval(kNoPushPollMs);
    connect(&poll_, &QTimer::timeout, this, [this]() {
        if (identity_loaded_ && isVisible()) {
            refresh();
        }
    });
    new QVBoxLayout{this};
    render_locked();
    bg_thread_ = std::thread{[this] { bg_run(); }};
}

ChatDialog::~ChatDialog() {
    {
        const std::lock_guard lock{bg_mu_};
        bg_stop_ = true;
    }
    bg_cv_.notify_all();
    if (bg_thread_.joinable()) {
        bg_thread_.join();
    }
}

// One worker thread keeps the bg_ client serialized; results reach the GUI
// thread through queued invocations, which Qt discards if this dialog is gone.
void ChatDialog::bg_run() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock{bg_mu_};
            bg_cv_.wait(lock, [this] { return bg_stop_ || !bg_jobs_.empty(); });
            if (bg_stop_ && bg_jobs_.empty()) {
                return;
            }
            job = std::move(bg_jobs_.front());
            bg_jobs_.pop_front();
        }
        job();
    }
}

void ChatDialog::bg_post(std::function<void()> job) {
    {
        const std::lock_guard lock{bg_mu_};
        bg_jobs_.push_back(std::move(job));
    }
    bg_cv_.notify_all();
}

void ChatDialog::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (identity_loaded_) {
        arm_poll();
        refresh();
        return;
    }
    check_chat_state();
}

void ChatDialog::arm_poll() {
    poll_.start();
}

// Probes the chat identity and vault when the dialog opens: without either,
// the password prompt is disabled and the reason shown instead of failing
// after the user typed a password.
void ChatDialog::check_chat_state() {
    try {
        identity_row_ = api_->chat_identity();
        meta_ = api_->vault();
    } catch (const std::exception&) {
        return; // unreachable: leave the prompt enabled, unlock will retry
    }
    if (identity_row_.has_value() && meta_.has_value()) {
        password_->setEnabled(true);
        unlock_btn_->setEnabled(true);
        return;
    }
    password_->setEnabled(false);
    unlock_btn_->setEnabled(false);
    if (!identity_row_.has_value()) {
        error_->setText(tr("No chat key yet — open Messages in the web app once to create one."));
    } else {
        error_->setText(tr("No vault on this account yet — create one in the web app."));
    }
    error_->show();
}

void ChatDialog::render_locked() {
    identity_loaded_ = false;
    poll_.stop();
    setWindowTitle(tr("Ether chat — %1 (locked)").arg(username_));
    if (locked_view_ == nullptr) {
        locked_view_ = new QWidget;
        const auto box = new QVBoxLayout{locked_view_};
        password_ = new QLineEdit;
        password_->setEchoMode(QLineEdit::Password);
        password_->setPlaceholderText(tr("Vault password"));
        error_ = new QLabel;
        error_->setProperty("role", "error");
        error_->setWordWrap(true);
        error_->hide();
        unlock_btn_ = new QPushButton{tr("Unlock chat")};
        unlock_btn_->setProperty("variant", "primary");
        unlock_btn_->setDefault(true);
        const auto row = new QHBoxLayout;
        row->addWidget(password_, 1);
        row->addWidget(unlock_btn_);
        box->addWidget(
            new QLabel{tr("Chat is end-to-end encrypted. Your chat key is sealed in your "
                          "vault — unlock to read and send in this window.")});
        box->addLayout(row);
        box->addWidget(error_);
        connect(unlock_btn_, &QPushButton::clicked, this,
                [this]() { load_identity(password_->text()); });
        connect(password_, &QLineEdit::returnPressed, this,
                [this]() { load_identity(password_->text()); });
        layout()->addWidget(locked_view_);
    }
    if (chat_view_ != nullptr) {
        chat_view_->hide();
    }
    locked_view_->show();
    password_->clear();
    error_->hide();
    password_->setFocus();
}

void ChatDialog::load_identity(const QString& password) {
    error_->hide();
    try {
        // The identity and vault meta were probed when the dialog opened; if
        // that probe could not reach the server, fetch them now.
        if (!identity_row_.has_value() || !meta_.has_value()) {
            identity_row_ = api_->chat_identity();
            meta_ = api_->vault();
        }
        if (!identity_row_.has_value()) {
            error_->setText(
                tr("No chat key yet — open Messages in the web app once to create one."));
            error_->show();
            return;
        }
        if (!meta_.has_value()) {
            error_->setText(tr("No vault on this account yet — create one in the web app."));
            error_->show();
            return;
        }
        const auto vault_key =
            ether::client::derive_vault_key(password.toStdString(), meta_->salt, meta_->iterations);
        const auto der =
            ether::client::open_sealed_text(vault_key, identity_row_->blob, identity_row_->iv);
        identity_key_ =
            std::vector<std::byte>(reinterpret_cast<const std::byte*>(der.data()),
                                   reinterpret_cast<const std::byte*>(der.data()) + der.size());
        identity_loaded_ = true;
        me_id_ = api_->me_id();
    } catch (const ether::client::client_error& err) {
        error_->setText(
            tr("Could not reach the vault: %1").arg(QString::fromStdString(err.title())));
        error_->show();
        return;
    } catch (const std::exception&) {
        error_->setText(tr("Wrong vault password."));
        error_->show();
        return;
    }
    render_chat();
    arm_poll();
    refresh();
}

void ChatDialog::render_chat() {
    setWindowTitle(tr("Ether chat — %1").arg(username_));
    resize(860, 560);
    if (chat_view_ == nullptr) {
        chat_view_ = new QWidget;
        const auto box = new QVBoxLayout{chat_view_};
        header_ = new QLabel;
        const auto split = new QSplitter;

        const auto left = new QWidget;
        const auto left_box = new QVBoxLayout{left};
        left_box->setContentsMargins(0, 0, 0, 0);
        new_chat_btn_ = new QPushButton{tr("New chat")};
        new_chat_btn_->setProperty("variant", "primary");
        convo_list_ = new QListWidget;
        left_box->addWidget(new_chat_btn_);
        left_box->addWidget(convo_list_, 1);

        const auto right = new QWidget;
        const auto right_box = new QVBoxLayout{right};
        right_box->setContentsMargins(0, 0, 0, 0);
        // Bubbles live in a plain scroll area; the layout adds a closing
        // stretch so short histories hug the bottom like the web. The
        // container carries the card look (white, rounded) like .dm-pane.
        messages_container_ = new QWidget;
        messages_container_->setObjectName(QStringLiteral("msgsCard"));
        messages_layout_ = new QVBoxLayout{messages_container_};
        messages_layout_->setContentsMargins(14, 14, 14, 14);
        messages_layout_->setSpacing(6);
        messages_layout_->addStretch(1);
        messages_scroll_ = new QScrollArea;
        messages_scroll_->setWidget(messages_container_);
        messages_scroll_->setWidgetResizable(true);
        input_ = new QLineEdit;
        input_->setPlaceholderText(tr("Type a message…"));
        emoji_btn_ = new QToolButton;
        emoji_btn_->setText(QStringLiteral("😀"));
        emoji_btn_->setToolTip(tr("Emoji"));
        emoji_btn_->setAutoRaise(true);
        send_btn_ = new QPushButton{tr("Send")};
        send_btn_->setProperty("variant", "primary");
        const auto input_row = new QHBoxLayout;
        input_row->addWidget(emoji_btn_);
        input_row->addWidget(input_, 1);
        input_row->addWidget(send_btn_);
        right_box->addWidget(messages_scroll_, 1);
        right_box->addLayout(input_row);

        split->addWidget(left);
        split->addWidget(right);
        split->setStretchFactor(0, 0);
        split->setStretchFactor(1, 1);
        split->setSizes({260, 600});
        box->addWidget(header_);
        box->addWidget(split, 1);

        // Emoji popup: a grid of buttons in a menu; picking inserts at the
        // cursor inside the input.
        auto* emoji_menu = new QMenu{emoji_btn_};
        auto* grid_holder = new QWidget;
        auto* grid = new QGridLayout{grid_holder};
        grid->setContentsMargins(6, 6, 6, 6);
        grid->setSpacing(2);
        for (int i = 0; i < static_cast<int>(sizeof(kEmoji) / sizeof(kEmoji[0])); i += 1) {
            auto* cell = new QPushButton{kEmoji[i]};
            cell->setFlat(true);
            cell->setCursor(Qt::PointingHandCursor);
            cell->setStyleSheet(
                QStringLiteral("QPushButton{font-size:18px;border:none;padding:2px;}"
                               "QPushButton:hover{background:#f5ece4;border-radius:6px;}"));
            const QString emoji = QString::fromUtf8(kEmoji[i]);
            connect(cell, &QPushButton::clicked, emoji_menu, [this, emoji, emoji_menu]() {
                input_->insert(emoji);
                emoji_menu->hide();
                input_->setFocus();
            });
            grid->addWidget(cell, i / 12, i % 12);
        }
        auto* holder = new QWidgetAction{emoji_menu};
        holder->setDefaultWidget(grid_holder);
        emoji_menu->addAction(holder);
        connect(emoji_btn_, &QToolButton::clicked, this, [this, emoji_menu]() {
            emoji_menu->exec(emoji_btn_->mapToGlobal(QPoint(0, -emoji_menu->sizeHint().height())));
        });

        // Selection change opens the conversation — keyboard arrows included,
        // not just mouse clicks.
        connect(convo_list_, &QListWidget::currentItemChanged, this,
                [this](QListWidgetItem* current, QListWidgetItem*) {
                    if (current == nullptr) {
                        return;
                    }
                    const int row = convo_list_->row(current);
                    if (row >= 0 && row < static_cast<int>(conversations_.size())) {
                        open_convo_ = conversations_[static_cast<std::size_t>(row)].id;
                        rendered_key_.clear();
                        refresh();
                    }
                });
        connect(new_chat_btn_, &QPushButton::clicked, this, [this]() { create_chat(); });
        connect(send_btn_, &QPushButton::clicked, this, [this]() { send(); });
        connect(input_, &QLineEdit::returnPressed, this, [this]() { send(); });
        layout()->addWidget(chat_view_);
    }
    locked_view_->hide();
    chat_view_->show();
    header_->setText(tr("Signed in as %1 · key unlocked").arg(username_));
    input_->setFocus();
}

QString ChatDialog::convo_name(const ether::client::chat_conversation& convo) const {
    if (convo.kind == "group") {
        return convo.title.empty() ? tr("Group chat") : QString::fromStdString(convo.title);
    }
    for (const auto& member : convo.members) {
        if (member.id != me_id_) {
            return QString::fromStdString(member.username);
        }
    }
    return tr("Direct message");
}

// The roster of one conversation: names, self marked, in server order.
QStringList ChatDialog::member_names(const ether::client::chat_conversation& convo) const {
    QStringList names;
    for (const auto& member : convo.members) {
        names << (member.id == me_id_ ? tr("you") : QString::fromStdString(member.username));
    }
    return names;
}

// The display line: names joined, past five members truncated (the full
// list goes into the list item's tooltip).
QString ChatDialog::members_line(const ether::client::chat_conversation& convo) const {
    const QStringList names = member_names(convo);
    if (names.size() > 5) {
        return tr("%1 and %2 more")
            .arg(QStringList{names.mid(0, 4)}.join(QStringLiteral(", ")))
            .arg(names.size() - 4);
    }
    return names.join(QStringLiteral(", "));
}

// The header carries the roster of the open conversation — the peer for a
// DM, names for a group — falling back to the sign-in line when nothing is
// open.
void ChatDialog::update_header() {
    for (const auto& convo : conversations_) {
        if (convo.id != open_convo_) {
            continue;
        }
        if (convo.kind == "group") {
            header_->setText(tr("%1 · %2").arg(convo_name(convo), members_line(convo)));
        } else {
            header_->setText(tr("%1 · signed in as %2").arg(convo_name(convo), username_));
        }
        return;
    }
    header_->setText(tr("Signed in as %1 · key unlocked").arg(username_));
}

// Every bag addressed to me is unwrapped with its wrapper's public key and
// filed under its era; a conversation with no readable bag is marked so later
// jobs skip the fetch. The bag carries the wrapper's key — eras sealed by a
// since-departed member still open (their wraps outlive their membership);
// the member list only backfills older payloads without the field. Runs on
// the GUI thread — the fetch itself happened on the background one.
void ChatDialog::apply_key_material(const std::string& cid, const RefreshResult& result) {
    if (key_failed_.contains(cid) || !result.have_key_material) {
        return;
    }
    bool any = false;
    for (const auto& bag : result.bags) {
        if (bag.user_id != me_id_ || conversation_keys_[cid].contains(bag.generation)) {
            continue;
        }
        std::string wrapper_key = bag.wrapped_by_key;
        if (wrapper_key.empty()) {
            for (const auto& member : result.members) {
                if (member.user_id == bag.wrapped_by) {
                    wrapper_key = member.public_key;
                    break;
                }
            }
        }
        if (wrapper_key.empty()) {
            continue;
        }
        try {
            conversation_keys_[cid][bag.generation] = ether::client::unwrap_conversation_key(
                identity_key_, wrapper_key, bag.blob, bag.iv, cid);
            any = true;
        } catch (const std::exception&) {
        }
    }
    if (!any && conversation_keys_[cid].empty()) {
        key_failed_[cid] = true;
    }
}

// Push path from the events socket; same guard as the poll so a push
// arriving mid-refresh never stacks work on the GUI thread.
void ChatDialog::push_refresh() {
    if (!identity_loaded_) {
        return;
    }
    refresh();
}

void ChatDialog::set_push_live(bool live) {
    if (push_live_ == live) {
        return;
    }
    push_live_ = live;
    poll_.setInterval(live ? kPushPollMs : kNoPushPollMs);
}

// One background job in flight; pushes and poll ticks landing mid-job set
// pending_refresh_ and the apply re-runs the fetch, so a burst coalesces
// instead of stacking and never drops the last message.
void ChatDialog::refresh() {
    if (!identity_loaded_) {
        return;
    }
    if (bg_busy_.exchange(true)) {
        pending_refresh_ = true;
        return;
    }
    const std::string cid = open_convo_;
    const bool need_key =
        !cid.empty() && !conversation_keys_.contains(cid) && !key_failed_.contains(cid);
    bg_post([this, cid, need_key] {
        RefreshResult result;
        result.cid = cid;
        try {
            result.conversations = bg_->list_conversations();
            result.ok = true;
        } catch (const std::exception&) {
            // transient: the next poll or push retries
        }
        if (!cid.empty()) {
            if (need_key) {
                try {
                    result.bags = bg_->conversation_key_bags(cid);
                    result.members = bg_->conversation_member_keys(cid);
                    result.have_key_material = true;
                } catch (const std::exception&) {
                }
            }
            try {
                result.messages = bg_->conversation_messages(cid);
                result.messages_ok = true;
                (void)bg_->mark_conversation_read(cid);
            } catch (const std::exception&) {
            }
        }
        QMetaObject::invokeMethod(
            this, [this, result] { apply_refresh(result); }, Qt::QueuedConnection);
    });
}

// GUI thread: apply one job's results. Kept in this order — key material
// first (message decryption needs it), then list, then bubbles.
void ChatDialog::apply_refresh(const RefreshResult& result) {
    bg_busy_ = false;
    apply_key_material(result.cid, result);
    if (result.ok) {
        conversations_ = result.conversations;
        // Keep the selection aligned with the refreshed list.
        const std::string selected = open_convo_;
        int selected_row = -1;
        convo_list_->blockSignals(true);
        convo_list_->clear();
        for (std::size_t i = 0; i < conversations_.size(); i += 1) {
            QString name = convo_name(conversations_[i]);
            if (conversations_[i].unread > 0) {
                name += QStringLiteral(" (%1)").arg(conversations_[i].unread);
            }
            if (conversations_[i].id == selected) {
                selected_row = static_cast<int>(i);
            }
            auto* item = new QListWidgetItem(name);
            if (conversations_[i].kind == "group") {
                item->setToolTip(
                    tr("Members: %1")
                        .arg(member_names(conversations_[i]).join(QStringLiteral(", "))));
            }
            convo_list_->addItem(item);
        }
        if (selected_row >= 0) {
            convo_list_->setCurrentRow(selected_row);
        }
        convo_list_->blockSignals(false);
    }
    update_header();
    // Bubbles only for the conversation still open; a switched selection
    // already spawned its own job.
    if (result.cid == open_convo_ && result.messages_ok) {
        apply_messages(result.cid, result.messages);
    }
    if (pending_refresh_.exchange(false)) {
        refresh();
    }
}

// One bubble row: mine right-aligned, theirs left, colors per the web theme.
// The sender line only appears for other people in group conversations, like
// the web's dm-pane.
void ChatDialog::apply_messages(const std::string& cid,
                                const std::vector<ether::client::chat_message>& rows) {
    message_rows_ = rows;
    const auto era_keys = conversation_keys_.find(cid);
    const std::size_t eras = era_keys == conversation_keys_.end() ? 0 : era_keys->second.size();
    QString render_key;
    for (const auto& message : message_rows_) {
        render_key += QString::fromStdString(message.id) + QLatin1Char('|');
    }
    // The held-era count rides the signature: adopting a new era must
    // re-render bubbles that were sealed placeholders before.
    render_key += QStringLiteral("|eras:%1").arg(static_cast<qulonglong>(eras));
    if (render_key == rendered_key_) {
        return; // nothing new: keep scroll position and text selection
    }
    rendered_key_ = render_key;

    bool is_group = false;
    for (const auto& convo : conversations_) {
        if (convo.id == cid) {
            is_group = convo.kind == "group";
            break;
        }
    }
    // Rebuild the bubbles. takeAt alone only detaches the layout item — the
    // row widgets would stay parented and pile up under the new ones, so
    // each row widget is destroyed explicitly.
    while (QLayoutItem* item = messages_layout_->takeAt(0)) {
        if (item->widget() != nullptr) {
            item->widget()->deleteLater();
        }
        delete item;
    }
    for (const auto& message : message_rows_) {
        const bool mine = message.sender_id == me_id_;
        QString body;
        const std::map<int, std::vector<std::byte>>::const_iterator era_key =
            era_keys == conversation_keys_.end()
                ? std::map<int, std::vector<std::byte>>::const_iterator{}
                : era_keys->second.find(message.key_generation);
        const bool readable =
            era_keys != conversation_keys_.end() && era_key != era_keys->second.end();
        if (readable) {
            try {
                body = QString::fromStdString(ether::client::open_chat_message(
                    era_key->second, cid, message.body, message.iv));
            } catch (const std::exception&) {
                body = tr("🔒 sealed — this key cannot read it");
            }
        } else {
            body = tr("🔒 sealed — no key for this conversation");
        }
        auto* row = new QWidget;
        auto* row_layout = new QHBoxLayout{row};
        row_layout->setContentsMargins(0, 0, 0, 0);
        row_layout->setSpacing(0);
        auto* bubble = new QFrame;
        bubble->setProperty("role", mine ? "bubbleMine" : "bubble");
        bubble->setMaximumWidth(480);
        auto* bubble_layout = new QVBoxLayout{bubble};
        bubble_layout->setContentsMargins(11, 7, 11, 6);
        bubble_layout->setSpacing(1);
        if (!mine && is_group) {
            auto* sender = new QLabel{QString::fromStdString(message.sender_username)};
            sender->setProperty("role", "sender");
            bubble_layout->addWidget(sender);
        }
        auto* text = new QLabel{body};
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        bubble_layout->addWidget(text);
        auto* time = new QLabel{short_time(message.created_at)};
        time->setProperty("role", "time");
        time->setAlignment(Qt::AlignRight);
        bubble_layout->addWidget(time);
        if (mine) {
            row_layout->addStretch(1);
            row_layout->addWidget(bubble);
        } else {
            row_layout->addWidget(bubble);
            row_layout->addStretch(1);
        }
        messages_layout_->addWidget(row);
    }
    messages_layout_->addStretch(1);
    // Land on the newest message once the new rows have their final heights.
    QTimer::singleShot(0, this, [this]() {
        auto* bar = messages_scroll_->verticalScrollBar();
        bar->setValue(bar->maximum());
    });
}

void ChatDialog::send() {
    const QString text = input_->text();
    if (text.isEmpty() || open_convo_.empty() || !conversation_keys_.contains(open_convo_)) {
        return;
    }
    try {
        // Sends go out under the newest era this session holds; the era rides
        // with the message so readers decrypt with the right key.
        const int era = conversation_keys_.at(open_convo_).rbegin()->first;
        const auto sealed = ether::client::seal_chat_message(
            conversation_keys_.at(open_convo_).at(era), open_convo_, text.toStdString());
        api_->send_chat_message(open_convo_, sealed.blob, sealed.iv, era);
        input_->clear();
        refresh();
    } catch (const ether::client::client_error& err) {
        if (err.status() == 400) {
            // The server only accepts the conversation's current era: this
            // session's cached one is stale (a member rewrote the eras while
            // the dialog sat open). Drop the wraps and refetch — the next
            // send goes out under whatever this identity can unwrap now.
            conversation_keys_.erase(open_convo_);
            key_failed_.erase(open_convo_);
            refresh();
            show_send_error("The chat key changed — try sending again.");
            return;
        }
        show_send_error(err.what());
    } catch (const std::exception& err) {
        show_send_error(err.what());
    }
}

// New chat: pick one person (local or a friend server's directory) and start
// the DM. Groups are started — and grown — in the web UI, which has the
// add-member flow. The creator owns the first key: generate one, wrap it for
// both sides with their public keys, and store the bag set.
void ChatDialog::create_chat() {
    if (!identity_loaded_) {
        return;
    }
    std::vector<ether::client::chat_domain> domains;
    try {
        domains = api_->chat_domains();
    } catch (const std::exception& err) {
        show_send_error(err.what());
        return;
    }
    QDialog dialog{this};
    dialog.setWindowTitle(tr("New chat"));
    dialog.setMinimumWidth(420);
    auto* box = new QVBoxLayout{&dialog};
    auto* domain_pick = new QComboBox;
    for (const auto& domain : domains) {
        domain_pick->addItem(domain.domain.empty() ? tr("Local users")
                                                   : QString::fromStdString(domain.label),
                             QString::fromStdString(domain.domain));
    }
    auto* people = new QListWidget;
    people->setSelectionMode(QAbstractItemView::SingleSelection);
    people->setMinimumHeight(220);
    auto* error = new QLabel;
    error->setProperty("role", "error");
    error->hide();
    const auto cancel = new QPushButton{tr("Cancel")};
    const auto create = new QPushButton{tr("Start chat")};
    create->setProperty("variant", "primary");
    // Return submits from anywhere in the dialog — tabbing to the button
    // should not be required.
    create->setDefault(true);
    create->setEnabled(false);
    const auto buttons = new QHBoxLayout;
    buttons->addWidget(cancel);
    buttons->addStretch();
    buttons->addWidget(create);
    box->addWidget(domain_pick);
    box->addWidget(people, 1);
    box->addWidget(error);
    box->addLayout(buttons);

    const auto load_people = [this, domain_pick, people, error]() {
        people->clear();
        error->hide();
        const QString domain = domain_pick->currentData().toString();
        try {
            if (domain.isEmpty()) {
                // Local users arrive with their member ids already attached.
                for (const auto& person : api_->list_chat_users()) {
                    auto* item = new QListWidgetItem(QString::fromStdString(person.handle), people);
                    item->setData(Qt::UserRole, QString::fromStdString(person.id));
                }
            } else {
                // Friend-domain people are handles; resolving happens on
                // create (it also creates the shadow user server-side).
                for (const auto& person : api_->chat_people(domain.toStdString())) {
                    auto* item = new QListWidgetItem(QString::fromStdString(person.handle), people);
                    item->setData(Qt::UserRole,
                                  QStringLiteral("@") + QString::fromStdString(person.handle));
                }
            }
        } catch (const std::exception& err) {
            error->setText(QString::fromUtf8(err.what()));
            error->show();
        }
    };
    connect(domain_pick, &QComboBox::currentIndexChanged, &dialog, load_people);
    connect(people, &QListWidget::itemSelectionChanged, &dialog,
            [create, people]() { create->setEnabled(people->selectedItems().size() > 0); });
    load_people();
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(create, &QPushButton::clicked, &dialog, [&]() {
        const auto selected = people->selectedItems();
        if (selected.isEmpty()) {
            return;
        }
        // Friend-domain people are handles: resolving creates the shadow
        // user server-side.
        const QString marker = selected.first()->data(Qt::UserRole).toString();
        const std::string member_id =
            marker.startsWith(QLatin1Char('@'))
                ? api_->resolve_chat_handle(marker.mid(1).toStdString()).id
                : marker.toStdString();
        try {
            const ether::client::chat_conversation convo =
                api_->create_conversation({member_id}, "");
            // Seed an era only for a bare conversation: the create dedupes to
            // an existing DM whose eras stand, and a replace here would cut
            // its whole history.
            if (!conversation_keys_.contains(convo.id) &&
                api_->conversation_key_bags(convo.id).empty()) {
                const auto fresh = random_conversation_key();
                std::vector<ether::client::chat_key_bag> bags;
                for (const auto& member : api_->conversation_member_keys(convo.id)) {
                    const auto sealed_bag = ether::client::wrap_conversation_key(
                        identity_key_, member.public_key, fresh, convo.id);
                    bags.push_back(ether::client::chat_key_bag{.user_id = member.user_id,
                                                               .wrapped_by = me_id_,
                                                               .wrapped_by_key = "",
                                                               .blob = sealed_bag.blob,
                                                               .iv = sealed_bag.iv});
                }
                // Cache under the era the server assigned — not an assumption.
                const int era = api_->put_conversation_key_bags(convo.id, bags);
                conversation_keys_[convo.id][era] = fresh;
            }
            open_convo_ = convo.id;
            rendered_key_.clear();
            dialog.accept();
            refresh();
            refresh();
            input_->setFocus();
        } catch (const std::exception& err) {
            error->setText(QString::fromUtf8(err.what()));
            error->show();
        }
    });
    dialog.exec();
}

void ChatDialog::show_send_error(const std::string& what) {
    QMessageBox::warning(this, tr("Ether chat"),
                         tr("Send failed: %1").arg(QString::fromUtf8(what)));
}

#include "chat_dialog.hpp"
