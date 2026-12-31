#include "vault_dialog.hpp"

#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QEvent>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRandomGenerator>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <boost/json.hpp>

#include <algorithm>
#include <optional>

#include <ether/client/vault_crypto.hpp>

#include "tray_theme.h"
#include "unlock_prompt.hpp"

namespace {

constexpr auto kAutoLockMs = 5 * 60 * 1000;
constexpr auto kCheckText = "ether-vault-check-v1";

// Sealed blobs and the check blob share the web's {blob, iv} json shape.
struct Sealed {
    std::string blob;
    std::string iv;
};

Sealed parse_sealed(const std::string& json_text) {
    const auto obj = boost::json::parse(json_text).as_object();
    const auto str = [&obj](const char* key) {
        const auto it = obj.find(key);
        return it != obj.end() && it->value().is_string() ? std::string{it->value().as_string()}
                                                          : std::string{};
    };
    return Sealed{str("blob"), str("iv")};
}

VaultEntry parse_entry(const std::string& json_text) {
    VaultEntry entry;
    const auto obj = boost::json::parse(json_text).as_object();
    const auto str = [&obj](const char* key) {
        const auto it = obj.find(key);
        return it != obj.end() && it->value().is_string()
                   ? QString::fromStdString(std::string{it->value().as_string()})
                   : QString{};
    };
    entry.title = str("title");
    entry.url = str("url");
    entry.username = str("username");
    entry.secret = str("secret");
    entry.notes = str("notes");
    return entry;
}

// Fresh 12-byte GCM nonce, base64'd — every seal needs a new one.
QString random_iv_b64() {
    QByteArray raw(12, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(raw.data()), 3);
    return QString::fromLatin1(raw.toBase64());
}

// Seals an entry into the web's wire format: JSON body, fresh IV, base64
// ciphertext||tag. Returns {blob, iv} for the item POST/PUT.
std::pair<std::string, std::string> seal_entry(const std::vector<std::byte>& key,
                                               const VaultEntry& entry) {
    const boost::json::object obj{{"title", entry.title.toStdString()},
                                  {"url", entry.url.toStdString()},
                                  {"username", entry.username.toStdString()},
                                  {"secret", entry.secret.toStdString()},
                                  {"notes", entry.notes.toStdString()}};
    const std::string json_text = boost::json::serialize(obj);
    const std::string iv = random_iv_b64().toStdString();
    return {ether::client::seal_text(key, json_text, iv), iv};
}

} // namespace

VaultDialog::VaultDialog(ether::client::api_client& api, const QString& username, QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{api}, username_{username} {
    setStyleSheet(tray_theme::style_sheet());
    setWindowTitle(tr("Ether vault — %1").arg(username_));
    resize(420, 210);
    auto_lock_.setSingleShot(true);
    auto_lock_.setInterval(kAutoLockMs);
    connect(&auto_lock_, &QTimer::timeout, this, [this]() { render_locked(); });
    installEventFilter(this);
    new QVBoxLayout{this};
    bg_thread_ = std::thread{[this] { bg_run(); }};
    render_locked();
}

VaultDialog::~VaultDialog() {
    {
        const std::lock_guard lock{bg_mu_};
        bg_stop_ = true;
    }
    bg_cv_.notify_all();
    if (bg_thread_.joinable()) {
        bg_thread_.join();
    }
}

void VaultDialog::bg_run() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock{bg_mu_};
            bg_cv_.wait(lock, [this] { return bg_stop_ || bg_job_ != nullptr; });
            if (bg_stop_ && bg_job_ == nullptr) {
                return;
            }
            job = std::move(bg_job_);
            bg_job_ = nullptr;
        }
        job();
    }
}

void VaultDialog::bg_post(std::function<void()> job) {
    {
        const std::lock_guard lock{bg_mu_};
        bg_job_ = std::move(job);
    }
    bg_cv_.notify_all();
}

// Any input re-arms the five-minute lock, like the web's behavior.
bool VaultDialog::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::KeyPress) {
        arm_auto_lock();
    }
    return QWidget::eventFilter(watched, event);
}

void VaultDialog::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    arm_auto_lock();
    check_vault_state();
}

void VaultDialog::arm_auto_lock() {
    auto_lock_.start();
}

// Probes the vault when the dialog opens: with no vault there is nothing to
// unlock, so the password prompt is disabled and the reason shown instead of
// failing after the user typed a password.
void VaultDialog::check_vault_state() {
    if (unlocked_view_ != nullptr && unlocked_view_->isVisible()) {
        return; // already unlocked: nothing to probe
    }
    try {
        meta_ = api_.vault();
    } catch (const std::exception&) {
        return; // unreachable: leave the prompt enabled, unlock will retry
    }
    if (meta_.has_value()) {
        password_->setEnabled(true);
        unlock_btn_->setEnabled(true);
        return;
    }
    password_->setEnabled(false);
    unlock_btn_->setEnabled(false);
    error_->setText(tr("No vault on this account yet — create one in the web app."));
}

void VaultDialog::render_locked() {
    // vector::clear() drops the ownership, not the bytes: scrub the key
    // material before release.
    std::fill(key_.begin(), key_.end(), std::byte{0});
    key_.clear();
    entries_.clear();
    folders_.clear();
    meta_.reset();
    auto_lock_.stop();
    setWindowTitle(tr("Ether vault — %1 (locked)").arg(username_));
    resize(440, 200);
    if (locked_view_ == nullptr) {
        locked_view_ = new QWidget;
        // Same prompt shape as the chat unlock: intro, password + confirm
        // row, and an error line whose height never reflows on a retry.
        UnlockPrompt prompt;
        auto* content = build_unlock_prompt(
            locked_view_, tr("Your vault is locked — unlock it to decrypt your passwords."),
            tr("Unlock"), QString(), prompt);
        password_ = prompt.password;
        unlock_btn_ = prompt.unlock;
        error_ = prompt.error;
        connect(unlock_btn_, &QPushButton::clicked, this, [this]() { unlock(password_->text()); });
        connect(password_, &QLineEdit::returnPressed, this,
                [this]() { unlock(password_->text()); });
        const auto box = new QVBoxLayout{locked_view_};
        box->setContentsMargins(16, 14, 16, 14);
        box->addWidget(content);
        box->addStretch(1);
        layout()->addWidget(locked_view_);
    }
    if (unlocked_view_ != nullptr) {
        unlocked_view_->hide();
    }
    locked_view_->show();
    password_->clear();
    error_->clear();
    password_->setFocus();
}

void VaultDialog::unlock(const QString& password) {
    error_->clear();
    try {
        if (!meta_.has_value()) {
            meta_ = api_.vault();
            if (!meta_.has_value()) {
                error_->setText(tr("No vault on this account yet — create one in the web app."));
                return;
            }
        }
    } catch (const ether::client::client_error& err) {
        // Server/network trouble is not a password problem — say so instead
        // of the blanket wrong-password text.
        error_->setText(
            tr("Could not reach the vault: %1").arg(QString::fromStdString(err.title())));
        return;
    }
    // PBKDF2 at 600k iterations is seconds of CPU: derive on the bg worker
    // and finish the unlock on the GUI thread via a queued invocation.
    unlock_btn_->setEnabled(false);
    password_->setEnabled(false);
    error_->setText(tr("Deriving key…"));
    bg_post([this, password = password.toStdString(), salt = meta_->salt,
             iterations = meta_->iterations, check_blob = meta_->check_blob] {
        std::vector<std::byte> key;
        std::string derive_error;
        try {
            key = ether::client::derive_vault_key(password, salt, iterations);
        } catch (const std::exception& err) {
            derive_error = err.what();
        }
        QMetaObject::invokeMethod(
            this,
            [this, key = std::move(key), derive_error, password, check_blob]() mutable {
                password_->setEnabled(true);
                unlock_btn_->setEnabled(true);
                try {
                    if (!derive_error.empty()) {
                        error_->setText(QString::fromStdString(derive_error));
                    } else {
                        // Prove the derived key before touching the items: the
                        // check blob decrypts to a constant only under the right key.
                        const auto check = parse_sealed(check_blob);
                        if (ether::client::open_sealed_text(key, check.blob, check.iv) !=
                            kCheckText) {
                            error_->setText(tr("Wrong vault password."));
                        } else {
                            key_ = std::move(key);
                            load_vault_data();
                            render_unlocked();
                        }
                    }
                } catch (const std::exception& err) {
                    error_->setText(QString::fromUtf8(err.what()));
                }
                // The password copy dies here; scrub it instead of waiting
                // for the allocator to hand the bytes out again.
                password.assign(password.size(), '\0');
            },
            Qt::QueuedConnection);
    });
}

// Fetches and decrypts under the verified key; commits only when both
// fetches succeed, so a failed refresh leaves the previous lists on screen.
void VaultDialog::load_vault_data() {
    std::vector<VaultFolder> folders;
    for (const auto& folder : api_.vault_folders()) {
        VaultFolder decrypted;
        decrypted.id = QString::fromStdString(folder.id);
        try {
            decrypted.name = QString::fromStdString(
                ether::client::open_sealed_text(key_, folder.name_blob, folder.name_iv));
        } catch (const std::exception&) {
            decrypted.name = tr("🔒 unreadable");
        }
        folders.push_back(std::move(decrypted));
    }
    std::vector<VaultEntry> entries;
    for (const auto& item : api_.vault_items()) {
        VaultEntry entry;
        entry.item_id = QString::fromStdString(item.id);
        entry.folder_id = QString::fromStdString(item.folder_id);
        entry.sealed_blob = QString::fromStdString(item.blob);
        entry.sealed_iv = QString::fromStdString(item.iv);
        try {
            const auto parsed =
                parse_entry(ether::client::open_sealed_text(key_, item.blob, item.iv));
            entry.title = parsed.title;
            entry.url = parsed.url;
            entry.username = parsed.username;
            entry.secret = parsed.secret;
            entry.notes = parsed.notes;
        } catch (const std::exception&) {
            entry.title = tr("🔒 sealed"); // not decryptable under this key
        }
        entries.push_back(std::move(entry));
    }
    folders_ = std::move(folders);
    entries_ = std::move(entries);
    // unlock() calls this before the unlocked view exists — nothing to
    // repaint yet; render_unlocked() does the first rebuild itself.
    if (rows_ != nullptr) {
        rebuild_rows();
    }
}

// An exception from the post-write reload escapes the click slot and kills
// the process; the write already landed, so the status line explains.
void VaultDialog::reload_after_write() {
    try {
        load_vault_data();
    } catch (const std::exception& err) {
        status_->setText(
            tr("Saved, but refreshing the list failed: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
    }
}

void VaultDialog::render_unlocked() {
    setWindowTitle(tr("Ether vault — %1").arg(username_));
    resize(700, 460);
    if (unlocked_view_ == nullptr) {
        unlocked_view_ = new QWidget;
        const auto box = new QVBoxLayout{unlocked_view_};
        search_ = new QLineEdit;
        search_->setPlaceholderText(tr("Search entries…"));
        search_->setClearButtonEnabled(true);
        const auto new_folder = new QPushButton{tr("New folder")};
        const auto new_entry = new QPushButton{tr("New entry")};
        new_entry->setProperty("variant", "primary");
        const auto search_row = new QHBoxLayout;
        search_row->addWidget(search_, 1);
        search_row->addWidget(new_folder);
        search_row->addWidget(new_entry);
        rows_ = new QTreeWidget;
        rows_->setRootIsDecorated(false);
        rows_->setAlternatingRowColors(true);
        rows_->setColumnCount(2);
        rows_->setHeaderLabels({tr("Title"), tr("Username")});
        rows_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        rows_->setSelectionMode(QAbstractItemView::SingleSelection);
        const auto actions = new QHBoxLayout;
        copy_user_btn_ = new QPushButton{tr("Copy username")};
        copy_secret_btn_ = new QPushButton{tr("Copy password")};
        reveal_btn_ = new QPushButton{tr("Reveal")};
        move_btn_ = new QToolButton;
        move_btn_->setText(tr("Move to ▾"));
        move_btn_->setToolButtonStyle(Qt::ToolButtonTextOnly);
        move_btn_->setPopupMode(QToolButton::InstantPopup);
        move_menu_ = new QMenu{move_btn_};
        move_btn_->setMenu(move_menu_);
        rename_folder_btn_ = new QPushButton{tr("Rename")};
        delete_folder_btn_ = new QPushButton{tr("Delete")};
        edit_btn_ = new QPushButton{tr("Edit entry")};
        delete_entry_btn_ = new QPushButton{tr("Delete entry")};
        delete_entry_btn_->setProperty("variant", "danger");
        const auto lock = new QPushButton{tr("Lock")};
        actions->addWidget(copy_user_btn_);
        actions->addWidget(copy_secret_btn_);
        actions->addWidget(reveal_btn_);
        actions->addWidget(move_btn_);
        actions->addWidget(edit_btn_);
        actions->addWidget(delete_entry_btn_);
        actions->addStretch();
        actions->addWidget(rename_folder_btn_);
        actions->addWidget(delete_folder_btn_);
        actions->addWidget(lock);
        reveal_ = new QLabel;
        reveal_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        reveal_->hide();
        status_ = new QLabel;
        status_->hide();
        box->addLayout(search_row);
        box->addWidget(rows_);
        box->addLayout(actions);
        box->addWidget(reveal_);
        box->addWidget(status_);
        connect(search_, &QLineEdit::textChanged, this, [this]() { rebuild_rows(); });
        connect(new_folder, &QPushButton::clicked, this, [this]() { create_folder(); });
        connect(new_entry, &QPushButton::clicked, this, [this]() { create_entry(); });
        connect(rename_folder_btn_, &QPushButton::clicked, this, [this]() { rename_folder(); });
        connect(delete_folder_btn_, &QPushButton::clicked, this, [this]() { delete_folder(); });
        connect(edit_btn_, &QPushButton::clicked, this, [this]() { edit_entry(); });
        connect(delete_entry_btn_, &QPushButton::clicked, this, [this]() { delete_entry(); });
        connect(move_menu_, &QMenu::aboutToShow, this, [this]() {
            // Rebuilt on every open so the checkmarks reflect the entry's
            // current folder.
            move_menu_->clear();
            const int index = selected_entry_index();
            if (index < 0) {
                return;
            }
            const QString current = entries_[static_cast<std::size_t>(index)].folder_id;
            for (const auto& folder : folders_) {
                auto* action = move_menu_->addAction(folder.name);
                action->setData(folder.id);
                action->setCheckable(true);
                action->setChecked(folder.id == current);
            }
            if (!folders_.empty()) {
                move_menu_->addSeparator();
            }
            auto* unfiled = move_menu_->addAction(tr("Unfiled"));
            unfiled->setData(QString{});
            unfiled->setCheckable(true);
            unfiled->setChecked(current.isEmpty());
        });
        connect(move_menu_, &QMenu::triggered, this,
                [this](QAction* action) { move_selected(action->data().toString()); });
        connect(rows_, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
                    reveal_->hide();
                    const int index =
                        current == nullptr ? -1 : current->data(0, Qt::UserRole).toInt();
                    const bool is_entry = index >= 0;
                    const bool is_folder = current != nullptr &&
                                           !current->data(0, Qt::UserRole + 1).toString().isEmpty();
                    copy_user_btn_->setEnabled(is_entry);
                    copy_secret_btn_->setEnabled(is_entry);
                    reveal_btn_->setEnabled(is_entry);
                    move_btn_->setEnabled(is_entry);
                    edit_btn_->setEnabled(is_entry);
                    delete_entry_btn_->setEnabled(is_entry);
                    rename_folder_btn_->setEnabled(is_folder);
                    delete_folder_btn_->setEnabled(is_folder);
                    if (is_entry) {
                        reveal_->setText(entries_[static_cast<std::size_t>(index)].secret);
                    }
                });
        connect(copy_user_btn_, &QPushButton::clicked, this, [this]() {
            const int index = selected_entry_index();
            if (index >= 0) {
                copy(entries_[static_cast<std::size_t>(index)].username, tr("Username"));
            }
        });
        connect(copy_secret_btn_, &QPushButton::clicked, this, [this]() {
            const int index = selected_entry_index();
            if (index >= 0) {
                copy(entries_[static_cast<std::size_t>(index)].secret, tr("Password"));
            }
        });
        // Reveal always reads the selected row first: a stale/empty label
        // would look like "it doesn't work".
        connect(reveal_btn_, &QPushButton::clicked, this, [this]() {
            const int index = selected_entry_index();
            if (index < 0) {
                status_->setText(tr("Pick an entry first"));
                status_->show();
                return;
            }
            reveal_->setText(entries_[static_cast<std::size_t>(index)].secret);
            reveal_->setVisible(!reveal_->isVisible());
        });
        connect(lock, &QPushButton::clicked, this, [this]() { render_locked(); });
        layout()->addWidget(unlocked_view_);
    }
    locked_view_->hide();
    unlocked_view_->show();
    search_->clear();
    rebuild_rows();
    status_->hide();
    reveal_->hide();
    copy_user_btn_->setEnabled(false);
    copy_secret_btn_->setEnabled(false);
    reveal_btn_->setEnabled(false);
    move_btn_->setEnabled(false);
    edit_btn_->setEnabled(false);
    delete_entry_btn_->setEnabled(false);
    rename_folder_btn_->setEnabled(false);
    delete_folder_btn_->setEnabled(false);
    arm_auto_lock();
}

int VaultDialog::selected_entry_index() const {
    const auto* item = rows_->currentItem();
    if (item == nullptr) {
        return -1;
    }
    const int index = item->data(0, Qt::UserRole).toInt();
    return index >= 0 && index < static_cast<int>(entries_.size()) ? index : -1;
}

QString VaultDialog::selected_folder_id() const {
    const auto* item = rows_->currentItem();
    return item == nullptr ? QString{} : item->data(0, Qt::UserRole + 1).toString();
}

void VaultDialog::rebuild_rows() {
    const QString needle = search_->text().trimmed();
    rows_->clear();
    rows_->setRootIsDecorated(!folders_.empty());
    const auto matches = [&needle](const VaultEntry& entry) {
        return needle.isEmpty() || entry.title.contains(needle, Qt::CaseInsensitive) ||
               entry.username.contains(needle, Qt::CaseInsensitive);
    };
    const auto add_entry = [&](std::size_t i, QTreeWidgetItem* parent) {
        auto* item = new QTreeWidgetItem(parent, {entries_[i].title, entries_[i].username});
        item->setData(0, Qt::UserRole, static_cast<int>(i));
        item->setData(0, Qt::UserRole + 2, entries_[i].item_id);
    };
    const auto add_folder_group = [&](const VaultFolder& folder) {
        auto* group = new QTreeWidgetItem(rows_, {folder.name, QString{}});
        group->setData(0, Qt::UserRole, -1);
        group->setData(0, Qt::UserRole + 1, folder.id);
        // A vault has few folders; collapsed groups only hide entries.
        group->setExpanded(true);
        return group;
    };

    int shown = 0;
    if (folders_.empty()) {
        for (std::size_t i = 0; i < entries_.size(); i += 1) {
            if (matches(entries_[i])) {
                add_entry(i, rows_->invisibleRootItem());
                shown += 1;
            }
        }
    } else {
        // Grouped: folders in position order, leftovers under "Unfiled".
        // While searching, groups with no hits collapse away.
        for (const auto& folder : folders_) {
            QTreeWidgetItem* group = add_folder_group(folder);
            int children = 0;
            for (std::size_t i = 0; i < entries_.size(); i += 1) {
                if (entries_[i].folder_id == folder.id && matches(entries_[i])) {
                    add_entry(i, group);
                    children += 1;
                    shown += 1;
                }
            }
            if (children == 0 && !needle.isEmpty()) {
                delete group;
            }
        }
        QTreeWidgetItem* group = new QTreeWidgetItem(rows_, {tr("Unfiled"), QString{}});
        group->setData(0, Qt::UserRole, -1);
        group->setExpanded(true);
        int children = 0;
        for (std::size_t i = 0; i < entries_.size(); i += 1) {
            if (entries_[i].folder_id.isEmpty() && matches(entries_[i])) {
                add_entry(i, group);
                children += 1;
                shown += 1;
            }
        }
        if (children == 0 && !needle.isEmpty()) {
            delete group;
        }
    }

    if (entries_.empty()) {
        rows_->insertTopLevelItem(0, new QTreeWidgetItem(rows_, {tr("No entries yet — add them "
                                                                    "in the web app."),
                                                                 QString{}}));
    } else if (shown == 0 && !needle.isEmpty()) {
        rows_->insertTopLevelItem(0, new QTreeWidgetItem(rows_, {tr("No matches."), QString{}}));
    }
}

void VaultDialog::create_folder() {
    if (key_.empty()) {
        // The auto-lock fired under the modal form: say so instead of
        // silently discarding the user's input.
        status_->setText(tr("The vault locked itself — unlock it, then try again."));
        status_->show();
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New folder"), tr("Folder name:"),
                                               QLineEdit::Normal, QString{}, &ok);
    if (!ok || name.trimmed().isEmpty()) {
        return;
    }
    try {
        const std::string iv = random_iv_b64().toStdString();
        api_.create_vault_folder(ether::client::seal_text(key_, name.toStdString(), iv), iv);
    } catch (const std::exception& err) {
        status_->setText(tr("Could not create the folder: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
        return;
    }
    status_->setText(tr("Folder created"));
    status_->show();
    reload_after_write();
}

void VaultDialog::rename_folder() {
    const QString folder_id = selected_folder_id();
    if (folder_id.isEmpty()) {
        return;
    }
    const auto it = std::find_if(folders_.begin(), folders_.end(),
                                 [&folder_id](const auto& f) { return f.id == folder_id; });
    if (it == folders_.end()) {
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Rename folder"), tr("Folder name:"),
                                               QLineEdit::Normal, it->name, &ok);
    if (!ok || name.trimmed().isEmpty() || name == it->name) {
        return;
    }
    try {
        const std::string iv = random_iv_b64().toStdString();
        api_.rename_vault_folder(folder_id.toStdString(),
                                 ether::client::seal_text(key_, name.toStdString(), iv), iv);
    } catch (const std::exception& err) {
        status_->setText(tr("Could not rename the folder: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
        return;
    }
    status_->setText(tr("Folder renamed"));
    status_->show();
    reload_after_write();
    restore_selection(QString{}, folder_id);
}

void VaultDialog::delete_folder() {
    const QString folder_id = selected_folder_id();
    if (folder_id.isEmpty()) {
        return;
    }
    const auto it = std::find_if(folders_.begin(), folders_.end(),
                                 [&folder_id](const auto& f) { return f.id == folder_id; });
    if (it == folders_.end()) {
        return;
    }
    const auto answer = QMessageBox::question(
        this, tr("Delete folder"),
        tr("Delete folder “%1”? Its entries stay — they become unfiled.").arg(it->name));
    if (answer != QMessageBox::Yes) {
        return;
    }
    try {
        api_.delete_vault_folder(folder_id.toStdString());
    } catch (const std::exception& err) {
        status_->setText(tr("Could not delete the folder: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
        return;
    }
    status_->setText(tr("Folder deleted"));
    status_->show();
    reload_after_write();
}

// Modal entry form, shared by create and edit. The password box gets a
// generator and a reveal toggle like the web's dialog. Returns nullopt on
// cancel; the chosen folder rides back in folder_id ('' = unfiled).
std::optional<VaultEntry> VaultDialog::entry_form(const VaultEntry* existing) {
    QDialog dialog{this};
    // The auto-lock filter only sees this dialog's events; the modal child
    // types through it, so its input must re-arm the lock too.
    dialog.installEventFilter(this);
    dialog.setWindowTitle(existing == nullptr ? tr("New entry") : tr("Edit entry"));
    dialog.setMinimumWidth(420);
    auto* box = new QVBoxLayout{&dialog};
    auto* title = new QLineEdit{existing == nullptr ? QString{} : existing->title};
    title->setPlaceholderText(tr("Example site"));
    auto* url = new QLineEdit{existing == nullptr ? QString{} : existing->url};
    url->setPlaceholderText(tr("https://example.com"));
    auto* user = new QLineEdit{existing == nullptr ? QString{} : existing->username};
    user->setPlaceholderText(tr("you@example.com"));
    auto* secret = new QLineEdit{existing == nullptr ? QString{} : existing->secret};
    secret->setEchoMode(QLineEdit::Password);
    secret->setPlaceholderText(QStringLiteral("••••••••••"));
    const auto generate = new QPushButton{tr("Generate")};
    const auto eye = new QPushButton{tr("Show")};
    const auto secret_row = new QHBoxLayout;
    secret_row->addWidget(secret, 1);
    secret_row->addWidget(generate);
    secret_row->addWidget(eye);
    auto* notes = new QLineEdit{existing == nullptr ? QString{} : existing->notes};
    notes->setPlaceholderText(tr("Notes (encrypted)"));
    auto* folder_pick = new QComboBox;
    folder_pick->addItem(tr("No folder"), QString{});
    for (const auto& folder : folders_) {
        folder_pick->addItem(folder.name, folder.id);
    }
    if (existing != nullptr) {
        folder_pick->setCurrentIndex(folder_pick->findData(existing->folder_id));
    }
    auto* error = new QLabel;
    error->setProperty("role", "error");
    error->hide();
    const auto cancel = new QPushButton{tr("Cancel")};
    const auto save = new QPushButton{existing == nullptr ? tr("Add entry") : tr("Save changes")};
    save->setProperty("variant", "primary");
    save->setDefault(true);
    const auto buttons = new QHBoxLayout;
    buttons->addWidget(cancel);
    buttons->addStretch();
    buttons->addWidget(save);
    box->addWidget(new QLabel{tr("Title")}, 0, Qt::AlignLeft);
    box->addWidget(title);
    title->setFocus();
    box->addWidget(new QLabel{tr("Website")}, 0, Qt::AlignLeft);
    box->addWidget(url);
    box->addWidget(new QLabel{tr("Username")}, 0, Qt::AlignLeft);
    box->addWidget(user);
    box->addWidget(new QLabel{tr("Password")}, 0, Qt::AlignLeft);
    box->addLayout(secret_row);
    box->addWidget(new QLabel{tr("Notes")}, 0, Qt::AlignLeft);
    box->addWidget(notes);
    if (!folders_.empty()) {
        box->addWidget(new QLabel{tr("Folder")}, 0, Qt::AlignLeft);
        box->addWidget(folder_pick);
    }
    box->addWidget(error);
    box->addLayout(buttons);
    connect(generate, &QPushButton::clicked, this, [secret]() {
        // 20 printable characters, no quote/backslash: safe to paste anywhere.
        const QString alphabet =
            QStringLiteral("ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789!@#$%^&*-_=+");
        QString password;
        for (int i = 0; i < 20; i += 1) {
            password +=
                alphabet.at(static_cast<int>(QRandomGenerator::system()->bounded(alphabet.size())));
        }
        secret->setText(password);
        secret->setEchoMode(QLineEdit::Password);
    });
    connect(eye, &QPushButton::clicked, this, [secret, eye]() {
        const bool showing = secret->echoMode() == QLineEdit::Normal;
        secret->setEchoMode(showing ? QLineEdit::Password : QLineEdit::Normal);
        eye->setText(showing ? tr("Show") : tr("Hide"));
    });
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(save, &QPushButton::clicked, &dialog, [&]() {
        if (title->text().trimmed().isEmpty() || secret->text().isEmpty()) {
            error->setText(tr("Title and password are required."));
            error->show();
            return;
        }
        dialog.accept();
    });
    const int code = dialog.exec();
    if (code != QDialog::Accepted) {
        return std::nullopt;
    }
    VaultEntry entry;
    if (existing != nullptr) {
        entry.item_id = existing->item_id;
        entry.sealed_blob = existing->sealed_blob;
        entry.sealed_iv = existing->sealed_iv;
    }
    entry.folder_id = folder_pick->currentData().toString();
    entry.title = title->text().trimmed();
    entry.url = url->text().trimmed();
    entry.username = user->text().trimmed();
    entry.secret = secret->text();
    entry.notes = notes->text().trimmed();
    return entry;
}

// Seals the form's plaintext with the live vault key and writes it: POST for
// a new entry, the item PUT (which owns blob/iv/folder) for an edit.
void VaultDialog::create_entry() {
    if (key_.empty()) {
        // The auto-lock fired under the modal form: say so instead of
        // silently discarding the user's input.
        status_->setText(tr("The vault locked itself — unlock it, then try again."));
        status_->show();
        return;
    }
    const auto entry = entry_form(nullptr);
    if (!entry.has_value()) {
        return;
    }
    try {
        const auto sealed = seal_entry(key_, *entry);
        const std::optional<std::string> folder =
            entry->folder_id.isEmpty() ? std::nullopt
                                       : std::optional{entry->folder_id.toStdString()};
        const auto created = api_.create_vault_item(sealed.first, sealed.second, folder);
        status_->setText(tr("Entry created"));
        status_->show();
        reload_after_write();
        restore_selection(QString::fromStdString(created.id), QString{});
    } catch (const std::exception& err) {
        status_->setText(tr("Could not create the entry: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
    }
}

void VaultDialog::edit_entry() {
    const int index = selected_entry_index();
    if (index < 0 || key_.empty()) {
        return;
    }
    const auto entry = entry_form(&entries_[static_cast<std::size_t>(index)]);
    if (!entry.has_value()) {
        return;
    }
    try {
        const auto sealed = seal_entry(key_, *entry);
        const std::optional<std::string> folder =
            entry->folder_id.isEmpty() ? std::nullopt
                                       : std::optional{entry->folder_id.toStdString()};
        api_.move_vault_item(entry->item_id.toStdString(), sealed.first, sealed.second, folder);
        status_->setText(tr("Entry saved"));
        status_->show();
        reload_after_write();
        restore_selection(entry->item_id, QString{});
    } catch (const std::exception& err) {
        status_->setText(tr("Could not save the entry: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
    }
}

void VaultDialog::delete_entry() {
    const int index = selected_entry_index();
    if (index < 0) {
        return;
    }
    const VaultEntry& entry = entries_[static_cast<std::size_t>(index)];
    const auto answer =
        QMessageBox::question(this, tr("Delete entry"),
                              tr("Delete “%1”? This cannot be undone.")
                                  .arg(entry.title.isEmpty() ? tr("Untitled") : entry.title));
    if (answer != QMessageBox::Yes) {
        return;
    }
    try {
        api_.delete_vault_item(entry.item_id.toStdString());
    } catch (const std::exception& err) {
        status_->setText(tr("Could not delete the entry: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
        return;
    }
    status_->setText(tr("Entry deleted"));
    status_->show();
    reload_after_write();
}

void VaultDialog::move_selected(const QString& folder_id) {
    const int index = selected_entry_index();
    if (index < 0) {
        return;
    }
    const VaultEntry& entry = entries_[static_cast<std::size_t>(index)];
    const std::optional<std::string> target =
        folder_id.isEmpty() ? std::nullopt : std::optional{folder_id.toStdString()};
    try {
        api_.move_vault_item(entry.item_id.toStdString(), entry.sealed_blob.toStdString(),
                             entry.sealed_iv.toStdString(), target);
    } catch (const std::exception& err) {
        status_->setText(tr("Could not move the entry: %1").arg(QString::fromUtf8(err.what())));
        status_->show();
        return;
    }
    status_->setText(tr("Entry moved"));
    status_->show();
    reload_after_write();
    restore_selection(entry.item_id, QString{});
}

// The tree rebuild after each operation drops the selection; re-select the
// row the user was on so follow-up actions (move several entries, rename
// again) stay one click away. Two known levels: folder group, then entries.
void VaultDialog::restore_selection(const QString& entry_id, const QString& folder_id) {
    const auto hit = [&entry_id, &folder_id](const QTreeWidgetItem* item) {
        return !entry_id.isEmpty() ? item->data(0, Qt::UserRole + 2).toString() == entry_id
                                   : !folder_id.isEmpty() &&
                                         item->data(0, Qt::UserRole + 1).toString() == folder_id;
    };
    for (int i = 0; i < rows_->topLevelItemCount(); i += 1) {
        auto* top = rows_->topLevelItem(i);
        if (hit(top)) {
            rows_->setCurrentItem(top);
            return;
        }
        for (int j = 0; j < top->childCount(); j += 1) {
            if (hit(top->child(j))) {
                rows_->setCurrentItem(top->child(j));
                return;
            }
        }
    }
}

void VaultDialog::copy(const QString& text, const QString& what) {
    QGuiApplication::clipboard()->setText(text);
    status_->setText(tr("%1 copied to the clipboard").arg(what));
    status_->show();
}

#include "vault_dialog.hpp"
