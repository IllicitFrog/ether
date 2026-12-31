#include "contacts_dialog.hpp"

#include <QColor>
#include <QComboBox>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>

#include "tray_theme.h"

namespace {

// Presence colors match the web's .presence-dot (common.css).
QString presence_dot(const QString& presence) {
    if (presence == QStringLiteral("online")) {
        return QStringLiteral("<span style=\"color:#57a15a\">●</span>");
    }
    if (presence == QStringLiteral("away")) {
        return QStringLiteral("<span style=\"color:#d0533d\">●</span>");
    }
    return QString{};
}

// The muted info line: up to organization · first email · first phone, like
// the web card. Empty pieces drop out.
QString contact_info(const ether::client::contact_entry& contact) {
    QStringList parts;
    if (!contact.organization.empty()) {
        parts << QString::fromStdString(contact.organization);
    }
    if (!contact.emails.empty()) {
        parts << QString::fromStdString(contact.emails.front());
    }
    if (!contact.phones.empty()) {
        parts << QString::fromStdString(contact.phones.front());
    }
    return parts.join(QStringLiteral(" · "));
}

// Contacts group under their name's first letter; non-A–Z under '#'.
QString group_letter(const QString& name) {
    const QChar first = name.isEmpty() ? QChar('#') : name.at(0).toUpper();
    return first >= 'A' && first <= 'Z' ? QString{first} : QStringLiteral("#");
}

} // namespace

ContactsDialog::ContactsDialog(ether::client::api_client& api, QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{api} {
    setStyleSheet(tray_theme::style_sheet());
    setWindowTitle(tr("Ether contacts"));
    resize(760, 560);
    const auto box = new QVBoxLayout{this};
    box->setContentsMargins(10, 10, 10, 10);
    box->setSpacing(8);

    const auto head = new QHBoxLayout;
    head->setSpacing(8);
    space_box_ = new QComboBox;
    space_box_->setMinimumContentsLength(24);
    space_box_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    connect(space_box_, &QComboBox::currentIndexChanged, this, [this](int) {
        update_new_btn();
        load_contacts();
    });
    search_ = new QLineEdit;
    search_->setPlaceholderText(tr("Search contacts…"));
    search_->setClearButtonEnabled(true);
    // The server filters; the debounce keeps each keystroke from firing one.
    search_debounce_.setSingleShot(true);
    search_debounce_.setInterval(300);
    connect(&search_debounce_, &QTimer::timeout, this, [this]() { load_contacts(); });
    connect(search_, &QLineEdit::textChanged, this, [this]() { search_debounce_.start(); });
    new_btn_ = new QPushButton{tr("New contact")};
    new_btn_->setProperty("variant", "primary");
    connect(new_btn_, &QPushButton::clicked, this, [this]() { new_contact(); });
    head->addWidget(space_box_);
    head->addWidget(search_, 1);
    head->addWidget(new_btn_);
    box->addLayout(head);

    rows_ = new QListWidget;
    hint_ = new QLabel;
    hint_->setProperty("role", "muted");
    hint_->setWordWrap(true);
    error_ = new QLabel;
    error_->setProperty("role", "error");
    error_->setWordWrap(true);
    error_->hide();

    edit_btn_ = new QPushButton{tr("Edit")};
    connect(edit_btn_, &QPushButton::clicked, this, [this]() { edit_contact(); });
    delete_btn_ = new QPushButton{tr("Delete")};
    delete_btn_->setProperty("variant", "danger");
    connect(delete_btn_, &QPushButton::clicked, this, [this]() { delete_contact(); });
    chat_btn_ = new QPushButton{tr("Open chat")};
    connect(chat_btn_, &QPushButton::clicked, this, [this]() { open_chat(); });
    const auto actions = new QHBoxLayout;
    actions->setSpacing(6);
    actions->addWidget(edit_btn_);
    actions->addWidget(delete_btn_);
    actions->addWidget(chat_btn_);
    actions->addStretch();

    box->addWidget(rows_, 1);
    box->addWidget(hint_);
    box->addWidget(error_);
    box->addLayout(actions);

    connect(rows_, &QListWidget::itemSelectionChanged, this, [this]() {
        const auto contact = selected_contact();
        edit_btn_->setEnabled(contact.has_value() && contact->can_edit);
        delete_btn_->setEnabled(contact.has_value() && contact->can_delete);
        chat_btn_->setEnabled(contact.has_value() && contact->linked.has_value());
    });
}

void ContactsDialog::set_open_chat(std::function<void(const QString& user_id)> callback) {
    open_chat_cb_ = std::move(callback);
}

void ContactsDialog::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    load_spaces();
}

QString ContactsDialog::current_sid() const {
    return space_box_ != nullptr && space_box_->currentIndex() >= 0
               ? space_box_->currentData().toString()
               : QString{};
}

std::optional<ether::client::contact_entry> ContactsDialog::selected_contact() const {
    const auto* item = rows_ == nullptr ? nullptr : rows_->currentItem();
    if (item == nullptr || item->data(Qt::UserRole).isNull()) {
        return std::nullopt; // letter headers carry no id
    }
    const QString id = item->data(Qt::UserRole).toString();
    for (const auto& contact : contacts_) {
        if (QString::fromStdString(contact.id) == id) {
            return contact;
        }
    }
    return std::nullopt;
}

// Contacts spaces owned by the caller plus ones shared with them; node
// shares and federated registry rows (no grant_id) skip, matching what the
// space routes actually serve. Viewer-role shares cannot create.
void ContactsDialog::load_spaces() {
    const QString previous = current_sid();
    spaces_.clear();
    try {
        for (auto& space : api_.list_spaces()) {
            if (space.kind == "contacts") {
                spaces_.push_back(
                    {QString::fromStdString(space.id), QString::fromStdString(space.name), true});
            }
        }
    } catch (const std::exception&) {
        // transient: the next open retries
    }
    try {
        for (auto& entry : api_.shared_with_me()) {
            if (entry.space_kind != "contacts" || entry.node_id.has_value() ||
                entry.grant_id.empty()) {
                continue;
            }
            const QString sid = QString::fromStdString(entry.space_id);
            const bool known =
                std::any_of(spaces_.begin(), spaces_.end(),
                            [&sid](const space_pick& pick) { return pick.sid == sid; });
            if (!known) {
                spaces_.push_back(
                    {sid,
                     QStringLiteral("%1 — %2").arg(QString::fromStdString(entry.space_name),
                                                   QString::fromStdString(entry.owner_username)),
                     entry.role != "viewer"});
            }
        }
    } catch (const std::exception&) {
        // transient: the next open retries
    }
    space_box_->blockSignals(true);
    space_box_->clear();
    for (const auto& space : spaces_) {
        space_box_->addItem(space.label, space.sid);
    }
    const int restore = space_box_->findData(previous);
    space_box_->setCurrentIndex(restore >= 0 ? restore : (spaces_.empty() ? -1 : 0));
    space_box_->setVisible(!spaces_.empty());
    space_box_->blockSignals(false);
    update_new_btn();
    load_people();
    load_contacts();
}

void ContactsDialog::load_people() {
    try {
        people_ = api_.chat_people();
    } catch (const std::exception&) {
        people_.clear(); // the editor form still works, minus linking
    }
}

// Viewer-role shares can look but not create; the combo's current pick decides.
void ContactsDialog::update_new_btn() {
    const bool editable = space_box_->currentIndex() >= 0 &&
                          static_cast<std::size_t>(space_box_->currentIndex()) < spaces_.size() &&
                          spaces_[static_cast<std::size_t>(space_box_->currentIndex())].editable;
    new_btn_->setEnabled(editable);
}

void ContactsDialog::load_contacts() {
    contacts_.clear();
    const QString sid = current_sid();
    if (!sid.isEmpty()) {
        try {
            contacts_ = api_.list_contacts(sid.toStdString(), search_->text().toStdString());
            error_->hide();
        } catch (const std::exception& err) {
            error_->setText(QString::fromUtf8(err.what()));
            error_->show();
        }
    }
    render_rows();
}

// Letter-grouped rows like the web: a header per letter, then contact rows
// carrying a presence dot and the muted info line.
void ContactsDialog::render_rows() {
    rows_->clear();
    const bool empty = spaces_.empty();
    rows_->setVisible(!empty);
    edit_btn_->setEnabled(false);
    delete_btn_->setEnabled(false);
    chat_btn_->setEnabled(false);
    if (empty) {
        hint_->setText(tr("No contacts spaces yet — create one in the web app, or ask for a "
                          "share."));
        hint_->show();
        return;
    }
    if (contacts_.empty()) {
        hint_->setText(search_->text().isEmpty() ? tr("No contacts yet — add one.")
                                                 : tr("No contacts match."));
        hint_->show();
        return;
    }
    hint_->hide();
    QString last_group;
    for (const auto& contact : contacts_) {
        const QString name = QString::fromStdString(contact.name);
        const QString group = group_letter(name);
        if (group != last_group) {
            last_group = group;
            auto* header = new QListWidgetItem(group, rows_);
            header->setFlags(Qt::NoItemFlags);
            QFont header_font = header->font();
            header_font.setBold(true);
            header->setFont(header_font);
            // Muted like the web's letter headers, not the ink list color.
            header->setForeground(QColor{QStringLiteral("#8a7365")});
        }
        auto* item = new QListWidgetItem(rows_);
        item->setData(Qt::UserRole, QString::fromStdString(contact.id));
        auto* row = new QWidget;
        auto* row_layout = new QVBoxLayout{row};
        row_layout->setContentsMargins(6, 4, 6, 4);
        row_layout->setSpacing(2);
        const QString dot = contact.linked.has_value()
                                ? presence_dot(QString::fromStdString(contact.linked->presence))
                                : QString{};
        auto* name_label =
            new QLabel{dot.isEmpty() ? name.toHtmlEscaped()
                                     : QStringLiteral("%1 %2").arg(dot, name.toHtmlEscaped())};
        // RichText exists only for the presence dot (a span we author); the
        // contact's own name is escaped so it cannot carry markup in.
        name_label->setTextFormat(Qt::RichText);
        name_label->setProperty("role", "rowName");
        row_layout->addWidget(name_label);
        const QString info = contact_info(contact);
        if (!info.isEmpty()) {
            auto* info_label = new QLabel{info};
            info_label->setTextFormat(Qt::PlainText);
            info_label->setProperty("role", "muted");
            row_layout->addWidget(info_label);
        }
        rows_->setItemWidget(item, row);
        // sizeHint alone clips the two-line rows once the theme's item
        // padding joins in — give each row explicit headroom.
        const QSize hint = row->sizeHint();
        item->setSizeHint(QSize{hint.width(), hint.height() + 10});
    }
    // Land on the first contact row (row 0 may be a letter header).
    for (int i = 0; i < rows_->count(); i += 1) {
        if (rows_->item(i)->flags().testFlag(Qt::ItemIsSelectable)) {
            rows_->setCurrentRow(i);
            break;
        }
    }
}

// Modal name/org/emails/phones/address/birthday/notes/link form.
std::optional<ether::client::contact_input>
ContactsDialog::contact_form(const ether::client::contact_entry* existing) {
    QDialog dialog{this};
    dialog.setWindowTitle(existing == nullptr ? tr("New contact") : tr("Edit contact"));
    dialog.setMinimumWidth(460);
    const auto box = new QVBoxLayout{&dialog};

    const auto add_field = [&box](const QString& label, QLineEdit* field) {
        box->addWidget(new QLabel{label});
        box->addWidget(field);
    };
    auto* name = new QLineEdit;
    add_field(tr("Name"), name);
    auto* organization = new QLineEdit;
    add_field(tr("Organization"), organization);
    box->addWidget(new QLabel{tr("Emails (one per line)")});
    auto* emails = new QPlainTextEdit;
    emails->setMaximumHeight(80);
    box->addWidget(emails);
    box->addWidget(new QLabel{tr("Phones (one per line)")});
    auto* phones = new QPlainTextEdit;
    phones->setMaximumHeight(80);
    box->addWidget(phones);
    auto* address = new QLineEdit;
    add_field(tr("Address"), address);
    auto* birthday = new QLineEdit;
    birthday->setPlaceholderText(tr("e.g. 1990-05-14"));
    add_field(tr("Birthday"), birthday);
    auto* notes = new QLineEdit;
    add_field(tr("Notes"), notes);
    box->addWidget(new QLabel{tr("Linked account")});
    auto* linked = new QComboBox;
    linked->addItem(tr("— not linked —"), QString{});
    for (const auto& person : people_) {
        linked->addItem(QString::fromStdString(person.handle), QString::fromStdString(person.id));
    }
    box->addWidget(linked);

    auto* error = new QLabel;
    error->setProperty("role", "error");
    error->hide();
    const auto cancel = new QPushButton{tr("Cancel")};
    const auto save = new QPushButton{tr("Save")};
    save->setProperty("variant", "primary");
    save->setDefault(true);
    save->setEnabled(false);
    const auto buttons = new QHBoxLayout;
    buttons->addWidget(cancel);
    buttons->addStretch();
    buttons->addWidget(save);
    box->addWidget(error);
    box->addLayout(buttons);

    if (existing != nullptr) {
        name->setText(QString::fromStdString(existing->name));
        organization->setText(QString::fromStdString(existing->organization));
        QStringList email_lines;
        for (const auto& email : existing->emails) {
            email_lines << QString::fromStdString(email);
        }
        emails->setPlainText(email_lines.join('\n'));
        QStringList phone_lines;
        for (const auto& phone : existing->phones) {
            phone_lines << QString::fromStdString(phone);
        }
        phones->setPlainText(phone_lines.join('\n'));
        address->setText(QString::fromStdString(existing->address));
        birthday->setText(QString::fromStdString(existing->birthday));
        notes->setText(QString::fromStdString(existing->notes));
        if (existing->linked.has_value()) {
            const QString linked_id = QString::fromStdString(existing->linked->id);
            if (linked->findData(linked_id) < 0) {
                // The linked account fell out of the directory (a severed
                // friendship): keep it selectable so saving preserves it.
                linked->addItem(QString::fromStdString(existing->linked->handle), linked_id);
            }
            linked->setCurrentIndex(linked->findData(linked_id));
        }
    }
    connect(name, &QLineEdit::textChanged, &dialog,
            [save, name]() { save->setEnabled(!name->text().trimmed().isEmpty()); });
    if (existing != nullptr) {
        save->setEnabled(!existing->name.empty());
    }
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(save, &QPushButton::clicked, &dialog, [&]() {
        if (name->text().trimmed().isEmpty()) {
            error->setText(tr("A contact needs a name."));
            error->show();
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted) {
        return std::nullopt;
    }
    ether::client::contact_input input;
    input.name = name->text().trimmed().toStdString();
    input.organization = organization->text().toStdString();
    const QStringList email_lines = emails->toPlainText().split('\n');
    for (const QString& line : email_lines) {
        if (!line.trimmed().isEmpty()) {
            input.emails.push_back(line.trimmed().toStdString());
        }
    }
    const QStringList phone_lines = phones->toPlainText().split('\n');
    for (const QString& line : phone_lines) {
        if (!line.trimmed().isEmpty()) {
            input.phones.push_back(line.trimmed().toStdString());
        }
    }
    input.address = address->text().toStdString();
    input.birthday = birthday->text().toStdString();
    input.notes = notes->text().toStdString();
    if (!linked->currentData().toString().isEmpty()) {
        input.linked_user_id = linked->currentData().toString().toStdString();
    }
    return input;
}

void ContactsDialog::new_contact() {
    const QString sid = current_sid();
    if (sid.isEmpty()) {
        return;
    }
    const auto input = contact_form(nullptr);
    if (!input.has_value()) {
        return;
    }
    try {
        api_.create_contact(sid.toStdString(), *input);
        error_->hide();
        load_contacts();
    } catch (const std::exception& err) {
        error_->setText(QString::fromUtf8(err.what()));
        error_->show();
    }
}

void ContactsDialog::edit_contact() {
    const auto contact = selected_contact();
    const QString sid = current_sid();
    if (!contact.has_value() || !contact->can_edit || sid.isEmpty()) {
        return;
    }
    const auto input = contact_form(&*contact);
    if (!input.has_value()) {
        return;
    }
    try {
        api_.update_contact(sid.toStdString(), contact->id, *input);
        error_->hide();
        load_contacts();
    } catch (const std::exception& err) {
        error_->setText(QString::fromUtf8(err.what()));
        error_->show();
    }
}

void ContactsDialog::delete_contact() {
    const auto contact = selected_contact();
    const QString sid = current_sid();
    if (!contact.has_value() || !contact->can_delete || sid.isEmpty()) {
        return;
    }
    if (QMessageBox::question(this, tr("Ether contacts"),
                              tr("Delete %1?").arg(QString::fromStdString(contact->name))) !=
        QMessageBox::Yes) {
        return;
    }
    try {
        api_.delete_contact(sid.toStdString(), contact->id);
        error_->hide();
        load_contacts();
    } catch (const std::exception& err) {
        error_->setText(QString::fromUtf8(err.what()));
        error_->show();
    }
}

void ContactsDialog::open_chat() {
    const auto contact = selected_contact();
    if (!contact.has_value() || !contact->linked.has_value()) {
        return;
    }
    if (open_chat_cb_ != nullptr) {
        open_chat_cb_(QString::fromStdString(contact->linked->id));
    }
}
