#include "chat_dialog.hpp"

#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSplitter>
#include <QTextBrowser>
#include <QVBoxLayout>

#include <ether/client/chat_crypto.hpp>
#include <ether/client/vault_crypto.hpp>

namespace {

constexpr auto kPollMs = 5000;

QString escape_html(const QString& text) {
    return text.toHtmlEscaped();
}

} // namespace

ChatDialog::ChatDialog(ether::client::api_client& api, const QString& username, QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{api}, username_{username} {
    setWindowTitle(tr("Ether chat — %1").arg(username_));
    resize(860, 560);
    poll_.setInterval(kPollMs);
    connect(&poll_, &QTimer::timeout, this, [this]() {
        if (identity_loaded_ && isVisible()) {
            refresh();
        }
    });
    new QVBoxLayout{this};
    render_locked();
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
        identity_row_ = api_.chat_identity();
        meta_ = api_.vault();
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
        error_->setStyleSheet(QStringLiteral("color: #991b1b;"));
        error_->setWordWrap(true);
        error_->hide();
        unlock_btn_ = new QPushButton{tr("Unlock chat")};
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
            identity_row_ = api_.chat_identity();
            meta_ = api_.vault();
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
        me_id_ = api_.me_id();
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
    void refresh();
}

void ChatDialog::render_chat() {
    setWindowTitle(tr("Ether chat — %1").arg(username_));
    resize(860, 560);
    if (chat_view_ == nullptr) {
        chat_view_ = new QWidget;
        const auto box = new QVBoxLayout{chat_view_};
        header_ = new QLabel;
        const auto split = new QSplitter;
        convo_list_ = new QListWidget;
        convo_list_->setMaximumWidth(260);
        const auto right = new QWidget;
        const auto right_box = new QVBoxLayout{right};
        messages_pane_ = new QTextBrowser;
        input_ = new QLineEdit;
        input_->setPlaceholderText(tr("Type a message…"));
        send_btn_ = new QPushButton{tr("Send")};
        const auto input_row = new QHBoxLayout;
        input_row->addWidget(input_, 1);
        input_row->addWidget(send_btn_);
        right_box->addWidget(messages_pane_, 1);
        right_box->addLayout(input_row);
        split->addWidget(convo_list_);
        split->addWidget(right);
        split->setStretchFactor(0, 0);
        split->setStretchFactor(1, 1);
        box->addWidget(header_);
        box->addWidget(split, 1);
        connect(convo_list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
            const int row = convo_list_->row(item);
            if (row >= 0 && row < static_cast<int>(conversations_.size())) {
                open_convo_ = conversations_[static_cast<std::size_t>(row)].id;
                messages_pane_->clear();
                refresh_messages();
            }
        });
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
        if (member.id != QString::fromStdString(me_id_)) {
            return QString::fromStdString(member.username);
        }
    }
    return tr("Direct message");
}

// The conversation key is unwrapped from the bag addressed to me; cached per
// conversation. wrapped_by is the user id of whoever wrapped the bag — the
// server always overwrites it with the actor — so it resolves to that
// member's current public key before the unwrap.
void ChatDialog::ensure_key(const std::string& cid) {
    if (conversation_keys_.contains(cid) || key_failed_.contains(cid)) {
        return;
    }
    try {
        const auto bags = api_.conversation_key_bags(cid);
        const auto members = api_.conversation_member_keys(cid);
        for (const auto& bag : bags) {
            if (bag.user_id != me_id_) {
                continue;
            }
            for (const auto& member : members) {
                if (member.user_id != bag.wrapped_by) {
                    continue;
                }
                conversation_keys_[cid] = ether::client::unwrap_conversation_key(
                    identity_key_, member.public_key, bag.blob, bag.iv, cid);
                return;
            }
        }
        key_failed_[cid] = true;
    } catch (const std::exception&) {
        key_failed_[cid] = true;
    }
}

void ChatDialog::refresh() {
    try {
        conversations_ = api_.list_conversations();
    } catch (const std::exception&) {
        return; // transient: the next poll retries
    }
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
        convo_list_->addItem(name);
    }
    if (selected_row >= 0) {
        convo_list_->setCurrentRow(selected_row);
    }
    convo_list_->blockSignals(false);
    if (!open_convo_.empty()) {
        refresh_messages();
    }
}

void ChatDialog::refresh_messages() {
    if (open_convo_.empty()) {
        return;
    }
    ensure_key(open_convo_);
    try {
        message_rows_ = api_.conversation_messages(open_convo_);
        api_.mark_conversation_read(open_convo_);
    } catch (const std::exception&) {
        return;
    }
    const bool have_key = conversation_keys_.contains(open_convo_);
    QString html;
    for (const auto& message : message_rows_) {
        const bool mine = message.sender_id == QString::fromStdString(me_id_);
        QString body;
        if (message.iv.empty()) {
            body = escape_html(QString::fromStdString(message.body)); // legacy plaintext row
        } else if (have_key) {
            try {
                body = escape_html(QString::fromStdString(ether::client::open_chat_message(
                    conversation_keys_.at(open_convo_), open_convo_, message.body, message.iv)));
            } catch (const std::exception&) {
                body = tr("🔒 sealed — this key cannot read it");
            }
        } else {
            body = tr("🔒 sealed — no key for this conversation");
        }
        html += QStringLiteral("<b>%1</b> · %2%3<br/>%4<br/>")
                    .arg(escape_html(QString::fromStdString(message.sender_username)),
                         escape_html(QString::fromStdString(message.created_at)),
                         mine ? tr(" · mine") : QString(), body);
    }
    messages_pane_->setHtml(html);
}

void ChatDialog::send() {
    const QString text = input_->text();
    if (text.isEmpty() || open_convo_.empty() || !conversation_keys_.contains(open_convo_)) {
        return;
    }
    try {
        const auto sealed = ether::client::seal_chat_message(conversation_keys_.at(open_convo_),
                                                             open_convo_, text.toStdString());
        api_.send_chat_message(open_convo_, sealed.blob, sealed.iv);
        input_->clear();
        // The keys PUT replaces the whole bag set, so post the full merged
        // set: every existing bag (re-stored as-is) plus wraps for any member
        // the set does not cover yet.
        const auto members = api_.conversation_member_keys(open_convo_);
        const auto bags = api_.conversation_key_bags(open_convo_);
        std::vector<ether::client::chat_key_bag> full = bags;
        for (const auto& member : members) {
            bool covered = false;
            for (const auto& bag : bags) {
                if (bag.user_id == member.user_id) {
                    covered = true;
                    break;
                }
            }
            if (covered) {
                continue;
            }
            const auto sealed_bag = ether::client::wrap_conversation_key(
                identity_key_, member.public_key, conversation_keys_.at(open_convo_), open_convo_);
            full.push_back(ether::client::chat_key_bag{.user_id = member.user_id,
                                                       .wrapped_by = member.user_id,
                                                       .blob = sealed_bag.blob,
                                                       .iv = sealed_bag.iv});
        }
        api_.put_conversation_key_bags(open_convo_, full);
        refresh_messages();
    } catch (const std::exception& err) {
        messages_pane_->append(
            tr("<i>send failed: %1</i>").arg(escape_html(QString::fromUtf8(err.what()))));
    }
}

#include "chat_dialog.hpp"
