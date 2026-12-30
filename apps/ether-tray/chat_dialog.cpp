#include "chat_dialog.hpp"

#include <QApplication>

#include "call_manager.hpp"
#include <QBuffer>
#include <QClipboard>
#include <QCloseEvent>
#include <QDate>
#include <QDialog>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMimeDatabase>
#include <QMimeType>
#include <QPixmap>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QToolButton>
#include <QToolTip>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>

#include <ether/client/vault_crypto.hpp>

#include "tray_icons.h"
#include "tray_theme.h"

namespace {

// Fallback cadences: with the events socket live, push delivers arrivals
// and the poll is just a 30s safety net; without push (old server, socket
// down) the poll is the only liveness path and stays at the snappy 5s.
constexpr auto kPushPollMs = 30000;
constexpr auto kNoPushPollMs = 5000;

// Attachments ride the same cap on both ends (server: 8 MiB of ciphertext).
constexpr qint64 kMaxAttachmentBytes = 8 * 1024 * 1024;

// The picker's emoji set: everyday faces, gestures, hearts and a few scene
// props. Plain unicode — the bubble QLabels render them natively. Same set
// as the web's picker (apps/web/src/components/messages-view.ts): keep in
// sync.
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

// The web's fmtBytes: B, then KiB/MiB/GiB/TiB with one decimal below 10.
QString byte_label(qint64 bytes) {
    if (bytes < 1024) {
        return QStringLiteral("%1 B").arg(bytes);
    }
    double value = static_cast<double>(bytes);
    int unit = -1;
    const char* const units[] = {"KiB", "MiB", "GiB", "TiB"};
    do {
        value /= 1024;
        unit += 1;
    } while (value >= 1024 && unit < 3);
    return QStringLiteral("%1 %2").arg(value >= 10 ? QString::number(value, 'f', 0)
                                                   : QString::number(value, 'f', 1),
                                       QString::fromLatin1(units[unit]));
}

// 32 random bytes for a brand-new conversation key.
std::vector<std::byte> random_conversation_key() {
    std::vector<std::byte> key(32);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(key.data()), 8);
    return key;
}

// The web's --c-ink-soft: the idle stroke of every header/composer icon.
const QColor kIconInk{0x8a, 0x73, 0x65};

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
        // Reopening always lands on the latest message of the open chat.
        open_at_bottom_ = true;
        arm_poll();
        refresh();
    } else if (!needs_unlock()) {
        // Nothing to unlock (no chat key, or the server is unreachable):
        // show why instead of a blank window.
        const QString reason = locked_reason();
        if (empty_state_ == nullptr) {
            empty_state_ = new QLabel;
            empty_state_->setProperty("role", "muted");
            empty_state_->setWordWrap(true);
            empty_state_->setAlignment(Qt::AlignCenter);
            layout()->addWidget(empty_state_);
        }
        empty_state_->setText(reason);
        empty_state_->show();
    } else {
        // The unlock prompt runs once the window is on screen. A decline
        // closes it — a locked chat window has no content of its own.
        QTimer::singleShot(0, this, [this] {
            if (identity_loaded_) {
                return;
            }
            if (prompt_unlock()) {
                chat_view_->show();
            } else {
                hide();
            }
        });
    }
    update_call_pane();
}

void ChatDialog::closeEvent(QCloseEvent* event) {
    // A tooltip left on a closing window lingers over whatever is behind it.
    QToolTip::hideText();
    // Mirrors the web: leaving the messages view ends the call, so no live
    // mic or camera hides behind a closed window. No-op when idle.
    if (call_manager_ != nullptr) {
        call_manager_->hangup();
    }
    QWidget::closeEvent(event);
}

// The call stage rides as the right pane's second page; the manager builds
// it per call and hands it over (the stack takes ownership). A locked chat
// can neither ring nor call — the stack only exists after render_chat().
void ChatDialog::attach_call_view(QWidget* view) {
    if (call_stack_ == nullptr) {
        return;
    }
    call_stack_->addWidget(view);
}

void ChatDialog::show_call_page(bool call) {
    if (call_stack_ == nullptr || call_stack_->count() < 2) {
        return;
    }
    if (call_stack_->currentIndex() == (call ? 1 : 0)) {
        return;
    }
    // The hidden page's buttons can leave a live tooltip behind them.
    QToolTip::hideText();
    call_stack_->setCurrentIndex(call ? 1 : 0);
}

// The stage is local to its conversation: visible only while the open
// conversation is the one being called, so other chats stay answerable
// mid-call and switching back returns to the live call.
void ChatDialog::update_call_pane() {
    show_call_page(call_manager_ != nullptr && call_manager_->in_conversation(open_convo_));
}

void ChatDialog::present_call(const std::string& cid) {
    show();
    raise();
    activateWindow();
    // Land inside the calling conversation; selecting it swaps the pane to
    // its stage (and later to its history once the call ends).
    for (std::size_t i = 0; i < conversations_.size(); i += 1) {
        if (conversations_[i].id != cid) {
            continue;
        }
        if (convo_list_->currentRow() == static_cast<int>(i)) {
            update_call_pane(); // already open: just surface the stage
        } else {
            convo_list_->setCurrentRow(static_cast<int>(i));
        }
        return;
    }
}

void ChatDialog::scroll_to_latest_soon() {
    QTimer::singleShot(0, this, [this] {
        auto* bar = messages_scroll_->verticalScrollBar();
        bar->setValue(bar->maximum());
        QTimer::singleShot(0, this, [this] {
            auto* settled = messages_scroll_->verticalScrollBar();
            settled->setValue(settled->maximum());
            update_jump_btn();
        });
    });
}

void ChatDialog::arm_poll() {
    poll_.start();
}

bool ChatDialog::needs_unlock() {
    if (identity_loaded_) {
        return false;
    }
    return locked_reason().isEmpty();
}

// Probes the server on each call, so an unreachable server reads as
// "nothing to unlock" instead of blocking startup on a dead connection.
QString ChatDialog::locked_reason() {
    try {
        identity_row_ = api_->chat_identity();
        meta_ = api_->vault();
    } catch (const std::exception&) {
        return tr("Could not reach the server — check the connection and try again.");
    }
    if (!identity_row_.has_value()) {
        return tr("No chat key yet — open Messages in the web app once to create one.");
    }
    if (!meta_.has_value()) {
        return tr("No vault on this account yet — create one in the web app.");
    }
    return {};
}

bool ChatDialog::prompt_unlock() {
    if (identity_loaded_) {
        return true;
    }
    QDialog dialog{this};
    dialog.setWindowTitle(tr("Unlock chat"));
    dialog.setStyleSheet(tray_theme::style_sheet());
    auto* intro = new QLabel{tr("Chat is end-to-end encrypted — unlock your vault key to "
                                "receive calls and messages in the tray.")};
    intro->setWordWrap(true);
    auto* password = new QLineEdit{&dialog};
    password->setEchoMode(QLineEdit::Password);
    password->setPlaceholderText(tr("Vault password"));
    auto* unlock = new QPushButton{tr("Unlock"), &dialog};
    unlock->setProperty("variant", "primary");
    unlock->setDefault(true);
    auto* later = new QPushButton{tr("Not now"), &dialog};
    auto* row = new QHBoxLayout;
    row->setSpacing(8);
    row->addWidget(password, 1);
    row->addWidget(unlock);
    row->addWidget(later);
    auto* error = new QLabel{&dialog};
    error->setProperty("role", "error");
    error->setWordWrap(true);
    error->hide();

    const auto box = new QVBoxLayout{&dialog};
    box->setContentsMargins(16, 14, 16, 14);
    box->setSpacing(10);
    box->addWidget(intro);
    box->addLayout(row);
    box->addWidget(error);
    dialog.resize(440, dialog.sizeHint().height());
    QObject::connect(later, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(unlock, &QPushButton::clicked, &dialog, &QDialog::accept);
    QObject::connect(password, &QLineEdit::returnPressed, &dialog, &QDialog::accept);

    while (dialog.exec() == QDialog::Accepted) {
        QString error_text;
        if (unlock_with(password->text(), &error_text)) {
            return true;
        }
        error->setText(error_text);
        error->show();
    }
    return false;
}

// Era keys and the poll live only after this succeeds, so calls and message
// refresh initialize right here — even while the dialog stays hidden.
bool ChatDialog::unlock_with(const QString& password, QString* error) {
    try {
        // The identity and vault meta were probed when the dialog opened; if
        // that probe could not reach the server, fetch them now.
        if (!identity_row_.has_value() || !meta_.has_value()) {
            identity_row_ = api_->chat_identity();
            meta_ = api_->vault();
        }
        if (!identity_row_.has_value()) {
            *error = tr("No chat key yet — open Messages in the web app once to create one.");
            return false;
        }
        if (!meta_.has_value()) {
            *error = tr("No vault on this account yet — create one in the web app.");
            return false;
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
        *error = tr("Could not reach the vault: %1").arg(QString::fromStdString(err.title()));
        return false;
    } catch (const std::exception&) {
        *error = tr("Wrong vault password.");
        return false;
    }
    render_chat();
    arm_poll();
    refresh();
    return true;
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
        input_->installEventFilter(this);
        // The composer mirrors the web: emoji button keeps its 😀, attach is
        // a paperclip icon, send an icon-only primary pill.
        emoji_btn_ = new QToolButton;
        emoji_btn_->setText(QStringLiteral("😀"));
        emoji_btn_->setToolTip(tr("Emoji"));
        emoji_btn_->setProperty("role", "iconBtn");
        attach_btn_ = new QToolButton;
        attach_btn_->setIcon(tray_icons::make(tray_icons::Icon::Paperclip, kIconInk));
        attach_btn_->setIconSize(QSize{18, 18});
        attach_btn_->setFixedSize(32, 32);
        attach_btn_->setToolTip(tr("Attach a file"));
        attach_btn_->setProperty("role", "iconBtn");
        connect(attach_btn_, &QToolButton::clicked, this, [this] {
            const QString path = QFileDialog::getOpenFileName(this, tr("Attach a file"));
            if (!path.isEmpty()) {
                set_pending_file(path);
            }
        });
        send_btn_ = new QPushButton;
        send_btn_->setProperty("variant", "primary");
        send_btn_->setProperty("shape", "pill");
        send_btn_->setIcon(tray_icons::make(tray_icons::Icon::Send, QColor{0xff, 0xff, 0xff}));
        send_btn_->setIconSize(QSize{18, 18});
        // Radius 18 squares out unless the height is exactly twice it (Qt QSS
        // clamps past-half radii to square corners).
        send_btn_->setFixedHeight(36);
        send_btn_->setToolTip(tr("Send"));
        const auto input_row = new QHBoxLayout;
        input_row->addWidget(emoji_btn_);
        input_row->addWidget(attach_btn_);
        input_row->addWidget(input_, 1);
        input_row->addWidget(send_btn_);
        right_box->addWidget(messages_scroll_, 1);
        // Jump-to-latest row: appears when the reader scrolled up, lights
        // when a message lands while they are away (matches the web).
        jump_btn_ = new QToolButton;
        jump_btn_->setText(tr("\u2193 jump to latest"));
        jump_btn_->setToolTip(tr("Go to the latest message"));
        jump_btn_->setProperty("role", "jump");
        jump_btn_->hide();
        auto* jump_row = new QHBoxLayout;
        jump_row->setContentsMargins(0, 0, 0, 0);
        jump_row->addStretch(1);
        jump_row->addWidget(jump_btn_);
        right_box->addLayout(jump_row);
        // The pending attachment chip sits above the input row; hidden while
        // empty, like the web's dm-att-pending.
        pending_row_ = new QWidget;
        auto* pending_layout = new QHBoxLayout{pending_row_};
        pending_layout->setContentsMargins(0, 4, 0, 0);
        pending_label_ = new QLabel;
        pending_label_->setProperty("role", "muted");
        auto* pending_remove = new QToolButton;
        pending_remove->setIcon(tray_icons::make(tray_icons::Icon::Close, kIconInk));
        pending_remove->setIconSize(QSize{14, 14});
        pending_remove->setFixedSize(24, 24);
        pending_remove->setToolTip(tr("Remove attachment"));
        pending_remove->setProperty("role", "iconBtn");
        connect(pending_remove, &QToolButton::clicked, this, [this] {
            pending_att_.reset();
            render_pending();
        });
        pending_layout->addStretch(1);
        pending_layout->addWidget(pending_label_);
        pending_layout->addWidget(pending_remove);
        pending_row_->hide();
        right_box->addWidget(pending_row_);
        right_box->addLayout(input_row);
        connect(jump_btn_, &QToolButton::clicked, this, [this] {
            auto* bar = messages_scroll_->verticalScrollBar();
            bar->setValue(bar->maximum());
            jump_lit_ = false;
            update_jump_btn();
        });
        connect(messages_scroll_->verticalScrollBar(), &QScrollBar::valueChanged, this,
                [this](int) { update_jump_btn(); });

        // The right pane swaps between the conversation and the call stage
        // (page 1, attached by the manager when a call starts).
        call_stack_ = new QStackedWidget;
        call_stack_->addWidget(right);
        split->addWidget(left);
        split->addWidget(call_stack_);
        split->setStretchFactor(0, 0);
        split->setStretchFactor(1, 1);
        split->setSizes({260, 600});
        const auto header_row = new QHBoxLayout;
        header_row->addWidget(header_, 1);
        // Calls turn the open conversation into a live E2E voice/video mesh.
        phone_btn_ = new QToolButton;
        phone_btn_->setIcon(tray_icons::make(tray_icons::Icon::Phone, kIconInk));
        phone_btn_->setIconSize(QSize{18, 18});
        phone_btn_->setFixedSize(32, 32);
        phone_btn_->setProperty("role", "iconBtn");
        phone_btn_->setToolTip(tr("Start a voice call"));
        connect(phone_btn_, &QToolButton::clicked, this, [this] {
            if (call_manager_ != nullptr && !open_convo_.empty()) {
                call_manager_->start(open_convo_, QStringLiteral("audio"));
            }
        });
        video_btn_ = new QToolButton;
        video_btn_->setIcon(tray_icons::make(tray_icons::Icon::Video, kIconInk));
        video_btn_->setIconSize(QSize{18, 18});
        video_btn_->setFixedSize(32, 32);
        video_btn_->setProperty("role", "iconBtn");
        video_btn_->setToolTip(tr("Start a video call"));
        connect(video_btn_, &QToolButton::clicked, this, [this] {
            if (call_manager_ != nullptr && !open_convo_.empty()) {
                call_manager_->start(open_convo_, QStringLiteral("video"));
            }
        });
        // Screen-first: rings as a video call with the share already live and
        // the camera lazily off until asked for.
        auto* screen_btn = new QToolButton;
        screen_btn->setIcon(tray_icons::make(tray_icons::Icon::Screen, kIconInk));
        screen_btn->setIconSize(QSize{18, 18});
        screen_btn->setFixedSize(32, 32);
        screen_btn->setProperty("role", "iconBtn");
        screen_btn->setToolTip(tr("Start a call sharing your screen"));
        connect(screen_btn, &QToolButton::clicked, this, [this] {
            if (call_manager_ != nullptr && !open_convo_.empty()) {
                call_manager_->start(open_convo_, QStringLiteral("screen"));
            }
        });
        header_row->addWidget(phone_btn_);
        header_row->addWidget(video_btn_);
        header_row->addWidget(screen_btn);
        box->addLayout(header_row);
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
                        open_at_bottom_ = true;
                        update_call_pane();
                        refresh();
                    }
                });
        connect(new_chat_btn_, &QPushButton::clicked, this, [this]() { create_chat(); });
        connect(send_btn_, &QPushButton::clicked, this, [this]() { send(); });
        connect(input_, &QLineEdit::returnPressed, this, [this]() { send(); });
        layout()->addWidget(chat_view_);
    }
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
    // Calls are tray-only and reach only call-capable clients: the buttons
    // live exactly while someone else in the open conversation could answer.
    const bool any_ready =
        std::any_of(conversations_.cbegin(), conversations_.cend(), [this](const auto& convo) {
            return convo.id == open_convo_ &&
                   std::any_of(convo.members.cbegin(), convo.members.cend(),
                               [this](const auto& member) {
                                   return member.id != me_id_ && member.call_ready;
                               });
        });
    if (phone_btn_ != nullptr) {
        phone_btn_->setEnabled(any_ready);
        phone_btn_->setToolTip(any_ready ? tr("Start a voice call")
                                         : tr("No call-capable app is running on their side"));
    }
    if (video_btn_ != nullptr) {
        video_btn_->setEnabled(any_ready);
        video_btn_->setToolTip(any_ready ? tr("Start a video call")
                                         : tr("No call-capable app is running on their side"));
    }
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
    // Attachment ciphertext the job should fetch: everything the message
    // list will carry minus what this cache has settled (decrypted, failed,
    // or sealed with no era held — those retry only when a key arrives).
    const std::set<std::string> settled = settled_attachment_ids();
    bg_post([this, cid, need_key, settled] {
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
                for (const auto& message : result.messages) {
                    if (!message.has_attachment() || settled.contains(message.attachment_id)) {
                        continue;
                    }
                    try {
                        result.attachments.emplace(message.attachment_id,
                                                   bg_->get_chat_attachment(message.attachment_id));
                    } catch (const std::exception&) {
                    }
                }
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
        // Fresh unlock with nothing open: land in the newest conversation
        // through the normal selection path (which pins the pane to latest).
        if (open_convo_.empty() && !conversations_.empty()) {
            convo_list_->setCurrentRow(0);
        }
    }
    update_header();
    // Bubbles only for the conversation still open; a switched selection
    // already spawned its own job.
    if (result.cid == open_convo_ && result.messages_ok) {
        apply_messages(result.cid, result.messages, result.attachments);
    }
    if (pending_refresh_.exchange(false)) {
        refresh();
    }
}

// One bubble row: mine right-aligned, theirs left, colors per the web theme.
// The sender line only appears for other people in group conversations, like
// the web's dm-pane.
void ChatDialog::apply_messages(
    const std::string& cid, const std::vector<ether::client::chat_message>& rows,
    const std::map<std::string, ether::client::chat_attachment_data>& attachments) {
    // Opening pins to latest even when the rows are unchanged from the cache;
    // otherwise follow the reader's position like arrivals do.
    const bool open_jump = std::exchange(open_at_bottom_, false);
    const bool follow = open_jump || at_bottom();
    const bool grew = rows.size() > message_rows_.size();
    message_rows_ = rows;
    const auto era_keys = conversation_keys_.find(cid);
    const auto era_of = [&era_keys, this](int generation) -> const std::vector<std::byte>* {
        if (era_keys == conversation_keys_.end()) {
            return nullptr;
        }
        const auto found = era_keys->second.find(generation);
        return found == era_keys->second.end() ? nullptr : &found->second;
    };
    // Fetched attachments decrypt here, where the era keys live; the cache
    // sizes ride the signature below so a late arrival repaints its bubble.
    for (const auto& [aid, payload] : attachments) {
        const auto found = std::find_if(message_rows_.begin(), message_rows_.end(),
                                        [&aid](const ether::client::chat_message& message) {
                                            return message.attachment_id == aid;
                                        });
        if (found == message_rows_.end()) {
            continue;
        }
        const std::vector<std::byte>* key = era_of(found->key_generation);
        if (key == nullptr) {
            continue; // sealed: a later wrap unlocks it, then the poll retries
        }
        try {
            const auto plain = ether::client::open_chat_bytes(*key, cid, payload.data, payload.iv);
            attachment_bytes_.emplace(aid, QByteArray(reinterpret_cast<const char*>(plain.data()),
                                                      static_cast<qsizetype>(plain.size())));
        } catch (const std::exception&) {
            attachment_failed_.insert(aid); // corrupt: refetching cannot help
        }
    }
    const std::size_t eras = era_keys == conversation_keys_.end() ? 0 : era_keys->second.size();
    QString render_key;
    for (const auto& message : message_rows_) {
        render_key += QString::fromStdString(message.id) + QLatin1Char('|');
    }
    // The held-era count rides the signature: adopting a new era must
    // re-render bubbles that were sealed placeholders before.
    render_key += QStringLiteral("|eras:%1").arg(static_cast<qulonglong>(eras));
    render_key += QStringLiteral("|att:%1:%2")
                      .arg(static_cast<qulonglong>(attachment_bytes_.size()))
                      .arg(static_cast<qulonglong>(attachment_failed_.size()));
    if (render_key == rendered_key_) {
        if (open_jump) {
            scroll_to_latest_soon(); // same history, reopened: still pin
        }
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
        const std::vector<std::byte>* key = era_of(message.key_generation);
        QString body;
        if (key != nullptr) {
            try {
                body = QString::fromStdString(
                    ether::client::open_chat_message(*key, cid, message.body, message.iv));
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
        bubble_layout->setSpacing(4);
        if (!mine && is_group) {
            auto* sender = new QLabel{QString::fromStdString(message.sender_username)};
            sender->setProperty("role", "sender");
            bubble_layout->addWidget(sender);
        }
        QWidget* attachment = message.has_attachment() ? attachment_row(message) : nullptr;
        if (attachment != nullptr) {
            bubble_layout->addWidget(attachment);
        }
        // An attachment-only message carries no text line.
        if (!(body.isEmpty() && attachment != nullptr)) {
            auto* text = new QLabel{body};
            text->setWordWrap(true);
            text->setTextInteractionFlags(Qt::TextSelectableByMouse);
            bubble_layout->addWidget(text);
        }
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
    // Follow the bottom when the reader is already there or the conversation
    // was just opened; an arrival while scrolled up lights the jump button.
    QTimer::singleShot(0, this, [this, follow, grew]() {
        auto* scroll_bar = messages_scroll_->verticalScrollBar();
        if (follow) {
            scroll_bar->setValue(scroll_bar->maximum());
        } else if (grew) {
            jump_lit_ = true;
        }
        update_jump_btn();
        // Second pass: word-wrapped bubbles reflow once more after the first
        // flush; pin again so the bottom really is the bottom.
        QTimer::singleShot(0, this, [this, follow]() {
            if (follow) {
                auto* settled = messages_scroll_->verticalScrollBar();
                settled->setValue(settled->maximum());
            }
            update_jump_btn();
        });
    });
}

bool ChatDialog::at_bottom() const {
    auto* bar = messages_scroll_->verticalScrollBar();
    return bar->maximum() - bar->value() < 80;
}

void ChatDialog::update_jump_btn() {
    if (messages_scroll_ == nullptr || jump_btn_ == nullptr) {
        return;
    }
    const bool bottom = at_bottom();
    if (bottom) {
        jump_lit_ = false;
    }
    // A hovered button that hides mid-hover leaves its tooltip on screen.
    if (bottom && jump_btn_->isVisible()) {
        QToolTip::hideText();
    }
    jump_btn_->setVisible(!bottom);
    jump_btn_->setText(jump_lit_ ? tr("\u2193 new messages") : tr("\u2193 jump to latest"));
    jump_btn_->setProperty("lit", jump_lit_);
    if (auto* style = jump_btn_->style()) {
        style->unpolish(jump_btn_);
        style->polish(jump_btn_);
    }
}

// Clipboard paste on the input: an image (screenshots) or a copied file
// becomes the pending attachment; text falls through to the normal paste.
// QLineEdit has no paste hook, so Ctrl+V is intercepted on the way in.
bool ChatDialog::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_V &&
            (key->modifiers() & (Qt::ControlModifier | Qt::MetaModifier)) != 0 &&
            grab_clipboard_attachment()) {
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

bool ChatDialog::grab_clipboard_attachment() {
    const QMimeData* mime = QApplication::clipboard()->mimeData();
    if (mime == nullptr) {
        return false;
    }
    if (mime->hasImage()) {
        const QImage image = qvariant_cast<QImage>(mime->imageData());
        if (image.isNull()) {
            return false;
        }
        QByteArray png;
        QBuffer buffer{&png};
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        set_pending(tr("pasted image"), QStringLiteral("image/png"), png);
        return true;
    }
    if (mime->hasUrls()) {
        const QString path = mime->urls().value(0).toLocalFile();
        if (path.isEmpty()) {
            return false;
        }
        set_pending_file(path);
        return true;
    }
    return false;
}

void ChatDialog::set_pending_file(const QString& path) {
    QFileInfo info{path};
    if (info.size() > kMaxAttachmentBytes) {
        QMessageBox::warning(this, tr("Ether chat"), tr("Attachments hold up to 8 MiB."));
        return;
    }
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QMimeType type = QMimeDatabase().mimeTypeForFile(path);
    set_pending(info.fileName(), type.name(), file.readAll());
}

void ChatDialog::set_pending(const QString& name, const QString& mime, const QByteArray& bytes) {
    if (static_cast<qint64>(bytes.size()) > kMaxAttachmentBytes) {
        QMessageBox::warning(this, tr("Ether chat"), tr("Attachments hold up to 8 MiB."));
        return;
    }
    if (bytes.isEmpty()) {
        QMessageBox::warning(this, tr("Ether chat"), tr("Empty files cannot be attached."));
        return;
    }
    pending_att_ = pending_attachment{.name = name, .mime = mime, .bytes = bytes};
    render_pending();
    input_->setFocus();
}

void ChatDialog::render_pending() {
    if (pending_att_.has_value()) {
        pending_label_->setText(
            tr("📎 %1 · %2").arg(pending_att_->name, byte_label(pending_att_->bytes.size())));
        pending_row_->show();
    } else {
        pending_row_->hide();
    }
}

std::set<std::string> ChatDialog::settled_attachment_ids() const {
    std::set<std::string> ids(attachment_failed_.begin(), attachment_failed_.end());
    for (const auto& [aid, bytes] : attachment_bytes_) {
        ids.insert(aid);
    }
    // Sealed attachments: without the message's era key there is nothing to
    // decrypt yet, so fetching would burn the link every poll for nothing.
    const auto era_keys = conversation_keys_.find(open_convo_);
    for (const auto& message : message_rows_) {
        if (!message.has_attachment() || (era_keys != conversation_keys_.end() &&
                                          era_keys->second.contains(message.key_generation))) {
            continue;
        }
        ids.insert(message.attachment_id);
    }
    return ids;
}

// One attachment inside a bubble: decrypted images render inline, other
// files collapse to a download chip, sealed or corrupt ones a locked name —
// mirroring the web's dm-att rows.
QWidget* ChatDialog::attachment_row(const ether::client::chat_message& message) {
    const auto cached = attachment_bytes_.find(message.attachment_id);
    const bool image = QString::fromStdString(message.attachment_mime)
                           .startsWith(QStringLiteral("image/"), Qt::CaseInsensitive);
    if (cached != attachment_bytes_.end() && image) {
        QPixmap pixmap;
        if (pixmap.loadFromData(cached->second) && !pixmap.isNull()) {
            if (pixmap.width() > 240 || pixmap.height() > 180) {
                pixmap = pixmap.scaled(240, 180, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            auto* label = new QLabel;
            label->setPixmap(pixmap);
            return label;
        }
    }
    auto* chip = new QFrame;
    chip->setProperty("role", "fileChip");
    auto* chip_layout = new QHBoxLayout{chip};
    chip_layout->setContentsMargins(8, 5, 8, 5);
    chip_layout->setSpacing(6);
    auto* icon_label =
        new QLabel{cached == attachment_bytes_.end() ? QStringLiteral("🔒") : QStringLiteral("📄")};
    const QString name = QString::fromStdString(message.attachment_name);
    auto* name_label = new QLabel{name.isEmpty() ? tr("attachment") : name};
    name_label->setWordWrap(false);
    chip_layout->addWidget(icon_label);
    chip_layout->addWidget(name_label);
    if (cached != attachment_bytes_.end()) {
        auto* size_label = new QLabel{byte_label(message.attachment_size)};
        size_label->setProperty("role", "muted");
        auto* save_btn = new QToolButton;
        save_btn->setText(QStringLiteral("⬇"));
        save_btn->setToolTip(tr("Save attachment"));
        save_btn->setAutoRaise(true);
        const std::string aid = message.attachment_id;
        connect(save_btn, &QToolButton::clicked, chip, [this, aid, name] {
            const auto bytes = attachment_bytes_.find(aid);
            if (bytes == attachment_bytes_.end()) {
                return;
            }
            const QString target = QFileDialog::getSaveFileName(this, tr("Save attachment"), name);
            if (target.isEmpty()) {
                return;
            }
            QFile out{target};
            if (!out.open(QIODevice::WriteOnly)) {
                QMessageBox::warning(this, tr("Ether chat"), tr("Could not write %1.").arg(target));
                return;
            }
            out.write(bytes->second);
        });
        chip_layout->addWidget(size_label);
        chip_layout->addWidget(save_btn);
    }
    return chip;
}

void ChatDialog::send() {
    const QString text = input_->text();
    if ((text.isEmpty() && !pending_att_.has_value()) || open_convo_.empty() ||
        !conversation_keys_.contains(open_convo_)) {
        return;
    }
    try {
        // Sends go out under the newest era this session holds; the era rides
        // with the message so readers decrypt with the right key. The pending
        // attachment seals under the same key and uploads first; the send
        // then claims it.
        const int era = conversation_keys_.at(open_convo_).rbegin()->first;
        const auto& key = conversation_keys_.at(open_convo_).at(era);
        std::string attachment_id;
        if (pending_att_.has_value()) {
            const QByteArray& bytes = pending_att_->bytes;
            const std::vector<std::byte> plain(
                reinterpret_cast<const std::byte*>(bytes.constData()),
                reinterpret_cast<const std::byte*>(bytes.constData()) + bytes.size());
            const auto sealed_att = ether::client::seal_chat_bytes(key, open_convo_, plain);
            attachment_id = api_->send_chat_attachment(
                open_convo_, pending_att_->name.toStdString(), pending_att_->mime.toStdString(),
                sealed_att.iv, sealed_att.blob);
        }
        const auto sealed = ether::client::seal_chat_message(key, open_convo_, text.toStdString());
        api_->send_chat_message(open_convo_, sealed.blob, sealed.iv, era, attachment_id);
        if (pending_att_.has_value()) {
            pending_att_.reset();
            render_pending();
        }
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

// New chat: pick one person from the local directory and start the DM.
// Groups are started — and grown — in the web UI, which has the add-member
// flow. The creator owns the first key: generate one, wrap it for both sides
// with their public keys, and store the bag set.
void ChatDialog::create_chat() {
    if (!identity_loaded_) {
        return;
    }
    QDialog dialog{this};
    dialog.setWindowTitle(tr("New chat"));
    dialog.setMinimumWidth(420);
    auto* box = new QVBoxLayout{&dialog};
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
    box->addWidget(people, 1);
    box->addWidget(error);
    box->addLayout(buttons);

    const auto load_people = [this, people, error]() {
        people->clear();
        error->hide();
        try {
            // The merged directory: locals plus this account's own friends.
            // Keyless people stay visible but disabled — E2EE needs their key.
            for (const auto& person : api_->chat_people()) {
                auto* item = new QListWidgetItem(QString::fromStdString(person.handle), people);
                item->setData(Qt::UserRole, QString::fromStdString(person.id));
                if (!person.has_chat_key) {
                    item->setText(tr("%1 — no chat key yet").arg(item->text()));
                    item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
                }
            }
        } catch (const std::exception& err) {
            error->setText(QString::fromUtf8(err.what()));
            error->show();
        }
    };
    connect(people, &QListWidget::itemSelectionChanged, &dialog,
            [create, people]() { create->setEnabled(people->selectedItems().size() > 0); });
    load_people();
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(create, &QPushButton::clicked, &dialog, [&]() {
        const auto selected = people->selectedItems();
        if (selected.isEmpty()) {
            return;
        }
        const std::string member_id = selected.first()->data(Qt::UserRole).toString().toStdString();
        try {
            const ether::client::chat_conversation convo =
                api_->create_conversation({member_id}, "");
            ensure_seeded_era(convo);
            open_convo_ = convo.id;
            rendered_key_.clear();
            open_at_bottom_ = true;
            dialog.accept();
            refresh();
            input_->setFocus();
        } catch (const std::exception& err) {
            error->setText(QString::fromUtf8(err.what()));
            error->show();
        }
    });
    dialog.exec();
}

// Seeds era 0 for a bare conversation: the create dedupes to an existing DM
// whose eras stand, and a replace here would cut its whole history.
void ChatDialog::ensure_seeded_era(const ether::client::chat_conversation& convo) {
    if (conversation_keys_.contains(convo.id) || !api_->conversation_key_bags(convo.id).empty()) {
        return;
    }
    const auto fresh = random_conversation_key();
    std::vector<ether::client::chat_key_bag> bags;
    for (const auto& member : api_->conversation_member_keys(convo.id)) {
        const auto sealed_bag =
            ether::client::wrap_conversation_key(identity_key_, member.public_key, fresh, convo.id);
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

// Contacts hands a linked account over here: create (or dedupe to) the DM,
// seed its era if bare, and land the reader inside it.
void ChatDialog::open_dm_with(const std::string& user_id) {
    show();
    raise();
    activateWindow();
    if (!identity_loaded_ || user_id.empty()) {
        return; // locked chat: the unlock prompt is showing, lists follow
    }
    try {
        const ether::client::chat_conversation convo = api_->create_conversation({user_id}, "");
        ensure_seeded_era(convo);
        open_convo_ = convo.id;
        rendered_key_.clear();
        open_at_bottom_ = true;
        refresh();
    } catch (const std::exception& err) {
        show_send_error(err.what());
    }
}

// Call support: era keys for an arbitrary conversation. A cached set answers
// immediately; otherwise one background fetch unwraps on the GUI thread and
// the callback fires there too (empty map = nothing held).
void ChatDialog::fetch_keys_for(
    const std::string& cid,
    const std::function<void(const std::map<int, std::vector<std::byte>>& eras)>& done) {
    const auto cached = conversation_keys_.find(cid);
    if (cached != conversation_keys_.end() && !cached->second.empty()) {
        done(cached->second);
        return;
    }
    if (!identity_loaded_ || key_failed_.contains(cid)) {
        done({});
        return;
    }
    bg_post([this, cid, done] {
        try {
            RefreshResult result;
            result.cid = cid;
            result.bags = bg_->conversation_key_bags(cid);
            result.members = bg_->conversation_member_keys(cid);
            result.have_key_material = true;
            QMetaObject::invokeMethod(
                this,
                [this, cid, result, done] {
                    apply_key_material(cid, result);
                    const auto eras = conversation_keys_.find(cid);
                    done(eras != conversation_keys_.end()
                             ? eras->second
                             : std::map<int, std::vector<std::byte>>{});
                },
                Qt::QueuedConnection);
        } catch (const std::exception&) {
            QMetaObject::invokeMethod(this, [done] { done({}); }, Qt::QueuedConnection);
        }
    });
}

std::optional<QString> ChatDialog::conversation_name(const std::string& cid) const {
    for (const auto& convo : conversations_) {
        if (convo.id == cid) {
            return convo_name(convo);
        }
    }
    return std::nullopt;
}

std::vector<std::string> ChatDialog::conversation_members(const std::string& cid) const {
    for (const auto& convo : conversations_) {
        if (convo.id == cid) {
            std::vector<std::string> ids;
            ids.reserve(convo.members.size());
            for (const auto& member : convo.members) {
                ids.push_back(member.id);
            }
            return ids;
        }
    }
    return {};
}

QString ChatDialog::member_name(const std::string& cid, const std::string& user_id) const {
    for (const auto& convo : conversations_) {
        if (convo.id != cid) {
            continue;
        }
        for (const auto& member : convo.members) {
            if (member.id == user_id) {
                return QString::fromStdString(member.username);
            }
        }
    }
    return QString::fromStdString(user_id);
}

void ChatDialog::set_call_manager(CallManager* manager) {
    call_manager_ = manager;
}

void ChatDialog::show_send_error(const std::string& what) {
    QMessageBox::warning(this, tr("Ether chat"),
                         tr("Send failed: %1").arg(QString::fromUtf8(what)));
}

#include "chat_dialog.hpp"
