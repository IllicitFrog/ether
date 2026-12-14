#include "vault_dialog.hpp"

#include <QClipboard>
#include <QEvent>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <boost/json.hpp>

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
}

void VaultDialog::arm_auto_lock() {
    auto_lock_.start();
}

void VaultDialog::render_locked() {
    key_.clear();
    entries_.clear();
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
        const auto unlock_btn = new QPushButton{tr("Unlock")};
        unlock_btn->setDefault(true);
        const auto row = new QHBoxLayout;
        row->addWidget(password_, 1);
        row->addWidget(unlock_btn);
        box->addLayout(row);
        box->addWidget(error_);
        connect(unlock_btn, &QPushButton::clicked, this, [this]() { unlock(password_->text()); });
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
        entries_.clear();
        for (const auto& item : api_.vault_items()) {
            entries_.push_back(
                parse_entry(ether::client::open_sealed_text(key_, item.blob, item.iv)));
        }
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

void VaultDialog::render_unlocked() {
    setWindowTitle(tr("Ether vault — %1").arg(username_));
    resize(620, 430);
    if (unlocked_view_ == nullptr) {
        unlocked_view_ = new QWidget;
        const auto box = new QVBoxLayout{unlocked_view_};
        search_ = new QLineEdit;
        search_->setPlaceholderText(tr("Search entries…"));
        search_->setClearButtonEnabled(true);
        rows_ = new QTreeWidget;
        rows_->setRootIsDecorated(false);
        rows_->setAlternatingRowColors(true);
        rows_->setColumnCount(2);
        rows_->setHeaderLabels({tr("Title"), tr("Username")});
        rows_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        rows_->setSelectionMode(QAbstractItemView::SingleSelection);
        const auto actions = new QHBoxLayout;
        const auto copy_user = new QPushButton{tr("Copy username")};
        const auto copy_secret = new QPushButton{tr("Copy password")};
        const auto reveal = new QPushButton{tr("Reveal")};
        const auto lock = new QPushButton{tr("Lock")};
        actions->addWidget(copy_user);
        actions->addWidget(copy_secret);
        actions->addWidget(reveal);
        actions->addStretch();
        actions->addWidget(lock);
        reveal_ = new QLabel;
        reveal_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        reveal_->hide();
        status_ = new QLabel;
        status_->hide();
        box->addWidget(search_);
        box->addWidget(rows_);
        box->addLayout(actions);
        box->addWidget(reveal_);
        box->addWidget(status_);
        connect(search_, &QLineEdit::textChanged, this, [this]() { rebuild_rows(); });
        connect(rows_, &QTreeWidget::currentItemChanged, this,
                [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
                    reveal_->hide();
                    if (current == nullptr)
                        return;
                    const int index = current->data(0, Qt::UserRole).toInt();
                    if (index >= 0 && index < static_cast<int>(entries_.size())) {
                        reveal_->setText(entries_[static_cast<std::size_t>(index)].secret);
                    }
                });
        connect(copy_user, &QPushButton::clicked, this, [this]() {
            const auto* item = rows_->currentItem();
            if (item == nullptr)
                return;
            const int index = item->data(0, Qt::UserRole).toInt();
            copy(entries_[static_cast<std::size_t>(index)].username, tr("Username"));
        });
        connect(copy_secret, &QPushButton::clicked, this, [this]() {
            const auto* item = rows_->currentItem();
            if (item == nullptr)
                return;
            const int index = item->data(0, Qt::UserRole).toInt();
            copy(entries_[static_cast<std::size_t>(index)].secret, tr("Password"));
        });
        // Reveal always reads the selected row first: a stale/empty label
        // would look like "it doesn't work".
        connect(reveal, &QPushButton::clicked, this, [this]() {
            const auto* item = rows_->currentItem();
            if (item == nullptr) {
                status_->setText(tr("Pick an entry first"));
                status_->show();
                return;
            }
            const int index = item->data(0, Qt::UserRole).toInt();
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
    arm_auto_lock();
}

void VaultDialog::rebuild_rows() {
    const QString needle = search_->text().trimmed();
    rows_->clear();
    for (std::size_t i = 0; i < entries_.size(); i += 1) {
        const VaultEntry& entry = entries_[i];
        if (!needle.isEmpty() && !entry.title.contains(needle, Qt::CaseInsensitive) &&
            !entry.username.contains(needle, Qt::CaseInsensitive)) {
            continue;
        }
        auto* item = new QTreeWidgetItem(rows_, {entry.title, entry.username});
        item->setData(0, Qt::UserRole, static_cast<int>(i));
    }
    if (entries_.empty()) {
        rows_->insertTopLevelItem(0, new QTreeWidgetItem(rows_, {tr("No entries yet — add them "
                                                                    "in the web app."),
                                                                 QString{}}));
    }
}

void VaultDialog::copy(const QString& text, const QString& what) {
    QGuiApplication::clipboard()->setText(text);
    status_->setText(tr("%1 copied to the clipboard").arg(what));
    status_->show();
}

#include "vault_dialog.hpp"
