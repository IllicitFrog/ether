#include "vault_dialog.hpp"

#include <QClipboard>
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

} // namespace

VaultDialog::VaultDialog(ether::client::api_client& api, const QString& username, QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{api}, username_{username} {
    setWindowTitle(tr("Ether vault — %1").arg(username_));
    resize(420, 210);
    auto_lock_.setSingleShot(true);
    auto_lock_.setInterval(kAutoLockMs);
    connect(&auto_lock_, &QTimer::timeout, this, [this]() { render_locked(); });
    installEventFilter(this);
    new QVBoxLayout{this};
    render_locked();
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
    error_->show();
}

void VaultDialog::render_locked() {
    key_.clear();
    entries_.clear();
    folders_.clear();
    meta_.reset();
    auto_lock_.stop();
    setWindowTitle(tr("Ether vault — %1 (locked)").arg(username_));
    resize(420, 170);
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
        unlock_btn_ = new QPushButton{tr("Unlock")};
        unlock_btn_->setDefault(true);
        const auto row = new QHBoxLayout;
        row->addWidget(password_, 1);
        row->addWidget(unlock_btn_);
        box->addLayout(row);
        box->addWidget(error_);
        connect(unlock_btn_, &QPushButton::clicked, this, [this]() { unlock(password_->text()); });
        connect(password_, &QLineEdit::returnPressed, this,
                [this]() { unlock(password_->text()); });
        layout()->addWidget(locked_view_);
    }
    if (unlocked_view_ != nullptr) {
        unlocked_view_->hide();
    }
    locked_view_->show();
    password_->clear();
    error_->hide();
    password_->setFocus();
}

void VaultDialog::unlock(const QString& password) {
    error_->hide();
    try {
        if (!meta_.has_value()) {
            meta_ = api_.vault();
            if (!meta_.has_value()) {
                error_->setText(tr("No vault on this account yet — create one in the web app."));
                error_->show();
                return;
            }
        }
        key_ =
            ether::client::derive_vault_key(password.toStdString(), meta_->salt, meta_->iterations);
        // Prove the derived key before touching the items: the check blob
        // decrypts to a constant only under the right key.
        const auto check = parse_sealed(meta_->check_blob);
        if (ether::client::open_sealed_text(key_, check.blob, check.iv) != kCheckText) {
            error_->setText(tr("Wrong vault password."));
            error_->show();
            return;
        }
        load_vault_data();
    } catch (const ether::client::client_error& err) {
        // Server/network trouble is not a password problem — say so instead
        // of the blanket wrong-password text.
        error_->setText(
            tr("Could not reach the vault: %1").arg(QString::fromStdString(err.title())));
        error_->show();
        return;
    } catch (const std::exception& err) {
        error_->setText(QString::fromUtf8(err.what()));
        error_->show();
        return;
    }
    render_unlocked();
}

// Fetches and decrypts everything under the already-verified key: folder
// names and entries alike. Runs again after every folder/move operation.
void VaultDialog::load_vault_data() {
    folders_.clear();
    for (const auto& folder : api_.vault_folders()) {
        VaultFolder decrypted;
        decrypted.id = QString::fromStdString(folder.id);
        try {
            decrypted.name = QString::fromStdString(
                ether::client::open_sealed_text(key_, folder.name_blob, folder.name_iv));
        } catch (const std::exception&) {
            decrypted.name = tr("🔒 unreadable");
        }
        folders_.push_back(std::move(decrypted));
    }
    entries_.clear();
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
        entries_.push_back(std::move(entry));
    }
    // unlock() calls this before the unlocked view exists — nothing to
    // repaint yet; render_unlocked() does the first rebuild itself.
    if (rows_ != nullptr) {
        rebuild_rows();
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
        const auto search_row = new QHBoxLayout;
        search_row->addWidget(search_, 1);
        search_row->addWidget(new_folder);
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
        const auto lock = new QPushButton{tr("Lock")};
        actions->addWidget(copy_user_btn_);
        actions->addWidget(copy_secret_btn_);
        actions->addWidget(reveal_btn_);
        actions->addWidget(move_btn_);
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
        connect(rename_folder_btn_, &QPushButton::clicked, this, [this]() { rename_folder(); });
        connect(delete_folder_btn_, &QPushButton::clicked, this, [this]() { delete_folder(); });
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
    load_vault_data();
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
    load_vault_data();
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
    load_vault_data();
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
    load_vault_data();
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
